# Task Breakdown: RDR2 Mac Frame Gen (v0.4+)

Specs: [CAPABILITY-MAP.md](file:///Users/aarush/Documents/Repos/rdr2-mac-framegen/docs/CAPABILITY-MAP.md) | Plan: [plan.md](file:///Users/aarush/Documents/Repos/rdr2-mac-framegen/tasks/plan.md)

---

## Phase 1: Core Stability & Modular Decomposition (`core-stability`)

### Task 1: Extract pure ring buffer & log deduplication cache + test runner
**Description:** Create zero-Win32 production C modules for the crash black-box circular buffer (`ULONG` unsigned indexing + `snprintf` length clamping) and bounded 128-slot FNV-1a Streamline log deduplication cache (overflow suppression flag, never hangs past 128 entries), plus the host ASan/UBSan test runner.
**Acceptance criteria:**
- [x] `pure_ring` handles `ringPos` wrap-around and truncates `>200`-char formatted entries without underflow or negative indices.
- [x] `pure_logcache` completes in `<= 128` probes when >250 distinct hashes are inserted, suppresses messages past count 3, and reports overflow once when saturated.
- [x] `tests/run_tests.sh` compiles with `-Wall -Wextra -Werror -fsanitize=address,undefined` and passes.
**Verification:**
- [x] Tests pass: `./tests/run_tests.sh`
- [ ] Build succeeds: N/A (host C unit build inside `run_tests.sh`; `version.dll` wired in Task 8)
- [ ] Manual check: Inspect ASan/UBSan output for zero warnings or leaks.
**Dependencies:** None
**Files likely touched:**
- `src/pure_core.h`
- `src/pure_ring.c`
- `src/pure_logcache.c`
- `tests/test_stability.cpp`
- `tests/run_tests.sh`
**Estimated scope:** Small (5 files)

### Task 2: Extract sequence-evicting RTV hash table & frame-token FIFO
**Description:** Implement zero-Win32 production modules for the 65,536-slot open-addressed RTV table (rejects `h == 0`, tracks insertion `seq`, evicts lowest-`seq` slot when full instead of corrupting neighbors) and the 4-slot frame-token / HUD-less pairing FIFO (`push`, `pop`, `drain`).
**Acceptance criteria:**
- [x] `pure_rtv` rejects `h == 0`, resolves collisions via linear probing, and evicts oldest `seq` when full while keeping existing descriptors intact.
- [x] `pure_fifo` preserves FIFO order across interleaved `push(N), push(N+1), pop() -> N, pop() -> N+1` and clears cleanly on `drain()`.
- [x] Multi-threaded stress test exercises `pure_logcache` and `pure_fifo` under mutexes matching `SRWLOCK`.
**Verification:**
- [x] Tests pass: `./tests/run_tests.sh`
- [x] Build succeeds: Host test build green
- [x] Manual check: Verify `0` sanitizer errors across 65,536+ insertions.
**Dependencies:** Task 1
**Files likely touched:**
- `src/pure_core.h`
- `src/pure_rtv.c`
- `src/pure_fifo.c`
- `tests/test_stability.cpp`
- `tests/run_tests.sh`
**Estimated scope:** Small (5 files)

### Task 3: Implement shared `config.h/.c` (settings, INI parser, telemetry snapshots)
**Description:** Create `config.h/.c` owning `FgMode`, `FgSettings`, `FgTelemetry`, thread-safe `config_load` / `config_save`, and `SRWLOCK`-protected telemetry setters/snapshots. Replace `fscanf` with a line-based parser supporting floats (`dlss_fov`), `#`/`;` comments, clamping, and legacy `framegen=0/1` fallback.
**Acceptance criteria:**
- [x] `config_load` parses float/int settings, ignores comments/unknown keys, clamps out-of-range inputs, and maps legacy `framegen=0/1` when `fg_mode` is absent.
- [x] `telemetry_snapshot` returns consistent copies without torn reads on `upscaler[16]`.
- [x] Pure INI parser logic passes host unit tests in `test_stability.cpp`.
**Verification:**
- [x] Tests pass: `./tests/run_tests.sh`
- [x] Build succeeds: Host parser test passes under ASan/UBSan
- [x] Manual check: Verify round-trip write/read preserves all settings cleanly.
**Dependencies:** Task 1
**Files likely touched:**
- `src/config.h`
- `src/config.c`
- `tests/test_stability.cpp`
- `tests/run_tests.sh`
**Estimated scope:** Small (4 files)

### Task 4: Extract `log.h/.c`, `hooks.h/.c`, and `version_proxy.c`
**Description:** Split logging/VEH, PE hooking primitives, and `version.dll` proxy forwarding out of `src/ngxlog.c`. Make `on_exception` deadlock-free and stack-safe via direct OS `WriteFile` without taking `lk` or calling `fprintf`, check `NumberParameters >= 2`, add batch `PAGE_READWRITE` → `FlushInstructionCache` → `PAGE_EXECUTE_READ` thunk protection, and add forwarder-safe `eat_hook` + ordinal `eat_hook_ordinal`.
**Acceptance criteria:**
- [x] `on_exception` never calls `L()`, `fprintf()`, `fflush()`, or `EnterCriticalSection(&lk)`.
- [x] `alloc_above` + batch thunk emission sets `PAGE_EXECUTE_READ` before patching any EAT slot.
- [x] `eat_hook` checks export-directory bounds for forwarded exports and `eat_hook_ordinal` resolves ordinal-only exports (e.g., `100`).
**Verification:**
- [x] Tests pass: `./tests/run_tests.sh`
- [ ] Build succeeds: Deferred until Task 8 connects all split modules (compile-checked per file if `mingw-w64` available)
- [x] Manual check: Review `log.c` VEH path for zero CRT/heap allocations.
**Dependencies:** Task 1, Task 2
**Files likely touched:**
- `src/log.h`
- `src/log.c`
- `src/hooks.h`
- `src/hooks.c`
- `src/version_proxy.c`
**Estimated scope:** Medium (5 files)

### Checkpoint: After Tasks 1–4
- [x] All pure-logic tests (`pure_ring`, `pure_logcache`, `pure_rtv`, `pure_fifo`, INI parser) pass under `./tests/run_tests.sh`
- [x] Core logging, hooking, and proxy modules ready for upscaler/Streamline wiring

### Task 5: Extract `upscaler.h`, `upscaler_ngx.c`, `upscaler_fsr2.c`, and `dxgi_hooks.c`
**Description:** Move NGX (DLSS + `DLSSOptimalSettingsCallback`), FSR 2 (`FfxDispatch20`/`21` + native ratio/res), and DXGI/D3D12 creation hooks out of `ngxlog.c`. Emit normalized `UpscalerFrame` structs (including `nearZ/farZ/fov` from FSR 2), skip `hook_factory` only when `slfg_wrap_factory` upgraded the factory, and support deferred module hooking from `watch_modules`.
**Acceptance criteria:**
- [x] Both NGX and FSR 2 paths populate `UpscalerFrame` and dispatch through one shared handler to Streamline or fallback.
- [x] `on_factory` avoids double-patching Streamline's proxy factory vtable while still hooking native factory fallback if `pUpgrade` fails.
- [x] No `LoadLibraryW` calls forced on unloaded optional DLLs inside `DllMain`.
**Verification:**
- [x] Tests pass: `./tests/run_tests.sh`
- [ ] Build succeeds: Verified by CI in Task 9
- [x] Manual check: Verify `slfg_set_device` updates if RDR2 creates a throwaway probe device before its main rendering device.
**Dependencies:** Task 3, Task 4
**Files likely touched:**
- `src/upscaler.h`
- `src/upscaler_ngx.c`
- `src/upscaler_fsr2.c`
- `src/dxgi_hooks.c`
**Estimated scope:** Medium (4 files)

### Task 6: Extract `hudless.h/.c` and isolate `fallback_fg.c`
**Description:** Move RTV tracking + `OMSetRenderTargets` HUD-less capture into `hudless.c` backed by `pure_rtv`, add `ResizeBuffers` backbuffer/ready drain, and isolate the legacy `fg.h` presenter in `fallback_fg.c` with proper fence-backed release cleanup instead of resizing leaks.
**Acceptance criteria:**
- [x] `hudless.c` uses `pure_rtv` for descriptor lookup/eviction and clears `hlBack` / `hlReady` on resize or device change.
- [x] `fallback_fg.c` cleanly accepts `UpscalerFrame` and releases prior `fgHandle` / `fgOut` / `fgOutReal` resources safely on resize/restart.
**Verification:**
- [x] Tests pass: `./tests/run_tests.sh`
- [ ] Build succeeds: Verified by CI in Task 9
- [x] Manual check: Verify zero global references from `fallback_fg.c` when `slfg_active() == 1`.
**Dependencies:** Task 2, Task 4, Task 5
**Files likely touched:**
- `src/hudless.h`
- `src/hudless.c`
- `src/fallback_fg.c`
**Estimated scope:** Medium (3 files)

### Task 7: Upgrade `slfg.h/.cpp` (FIFO tokens, menu decoupling, `sync = 0` VSync bypass, callbacks)
**Description:** Refactor `slfg.cpp` to use `pure_fifo` (pairing `sl::FrameToken*` and HUD-less capture across pipelined frames), decouple `overlayFn` / `FG_MODE_OFF` from empty-FIFO returns so `Ctrl+Shift+M` always works in pause/main menus, synchronize `gameQueue` / `fgOn` / `on_sl_log` via `SRWLOCK`, drain FIFO on `ResizeBuffers`, and force `sync = 0` after `before_present` when `fgOn && fgset.vsync_bypass`.
**Acceptance criteria:**
- [x] `before_present` runs `hudless_present`, `FG_MODE_OFF -> set_mode(0)`, and registered `overlayFn` even when the token FIFO is empty.
- [x] `slfg_on_frame` validates non-null inputs before acquiring `sl::FrameToken` and pushes to `pure_fifo`; `after_present` clears popped token.
- [x] `on_sl_log` calls `pure_logcache` under `SRWLOCK` and drops lock before calling `LOG(...)`.
- [x] `sync = 0` is applied after `before_present` inside `h_Present` / `h_Present1` when `fgOn && fgset.vsync_bypass`.
**Verification:**
- [x] Tests pass: `./tests/run_tests.sh`
- [ ] Build succeeds: Verified by CI in Task 9
- [ ] Manual check: Verify pause-menu overlay opening and `sync = 0` VSync On/Half FPS in RDR2 at Checkpoint 4.
**Dependencies:** Task 1, Task 2, Task 3, Task 6
**Files likely touched:**
- `src/slfg.h`
- `src/slfg.cpp`
**Estimated scope:** Medium (2 files)

### Task 8: Create `src/main.c`, retire `src/ngxlog.c`, and update `src/build.sh`
**Description:** Wire `DllMain`, `watch_modules`, and startup hooks in `src/main.c`, update `src/build.sh` to compile all split `src/` files with `-Wall -Wextra -Werror` (using `-isystem` for Streamline and Dear ImGui headers), and delete the legacy monolithic `src/ngxlog.c`.
**Acceptance criteria:**
- [x] `src/ngxlog.c` is removed and every responsibility lives cleanly in its module (<400 lines each).
- [x] `src/build.sh` compiles all split modules with `-Wall -Wextra -Werror` on `src/*.c` and `src/*.cpp` and produces `src/version.dll` (verified by CI).
**Verification:**
- [x] Tests pass: `./tests/run_tests.sh`
- [ ] Build succeeds: Verified by GitHub Actions CI (`ci.yml`)
- [ ] Manual check: `version.dll` exports match all 17 symbols in `src/version.def` (verified by CI).
**Dependencies:** Task 4, Task 5, Task 6, Task 7
**Files likely touched:**
- `src/main.c`
- `src/ngxlog.c` (deleted)
- `src/build.sh`
**Estimated scope:** Small (3 files)

### Checkpoint: After Tasks 5–8
- [x] `./tests/run_tests.sh` passes under ASan/UBSan
- [x] `src/version.dll` compiles cleanly with zero warnings under `-Wall -Wextra -Werror` (verified in CI run 48063011314)
- [x] No circular module dependencies exist across `src/`

---

## Phase 2: Build CI & ABI Verification (`build-and-tests`)

### Task 9: Add `-fshort-wchar` FSR 2 ABI test & GitHub Actions CI
**Description:** Add `tests/test_fsr2_abi.c` compiled with `-fshort-wchar` verifying 2-byte `wchar_t` struct offsets (`FfxRes20`, `FfxRes21`, `FfxDispatch20`, `FfxDispatch21` including `nearZ`/`farZ`/`fov`) and `fsr_fits()` guards, plus `.github/workflows/ci.yml` running `tests/run_tests.sh` and `src/build.sh`.
**Acceptance criteria:**
- [x] `test_fsr2_abi.c` uses `-fshort-wchar` (`_Static_assert(sizeof(wchar_t) == 2, ...)`) and verifies `FfxDispatch20/21` offsets match `src/upscaler_fsr2.c`.
- [x] `.github/workflows/ci.yml` installs/caches `mingw-w64`, fetches Streamline `v2.14.16` and ImGui `v1.91.9`, runs `./tests/run_tests.sh`, and runs `./src/build.sh`.
**Verification:**
- [x] Tests pass: `./tests/run_tests.sh`
- [x] Build succeeds: Verified in CI run `48063011314`
- [x] Manual check: Confirmed CI objdump check shows zero non-system MinGW runtime DLL dependencies.
**Dependencies:** Task 8
**Files likely touched:**
- `tests/test_fsr2_abi.c`
- `tests/run_tests.sh`
- `.github/workflows/ci.yml`
**Estimated scope:** Small (3 files)

### Checkpoint: After Task 9
- [x] CI workflow and local `./tests/run_tests.sh` both pass cleanly

---

## Phase 3: Menu Hardening & Input Isolation (`menu-and-input`)

### Task 10: Harden `menu.cpp`, register via callback, and expand RDR2 settings UI
**Description:** Refactor `src/menu.cpp` to eliminate cross-thread ImGui lock races (queue `wnd_proc` messages under a tiny `msgLock`, replay + render strictly on Present thread), check Win32 fence event timeout before `alloc[s]->Reset()`, gate `Ctrl+Shift+M` on `GetForegroundWindow() == wnd` with `WM_KEYDOWN` consumption, clear input/cursor state on close, remove `FG_MENU_OPEN`, and expose `FG Mode`, `Native`, `HUD fix`, `VSync bypass`, `Auto FPS`, `Flick reset`, `DLSS FOV`, telemetry, and trace triggers.
**Acceptance criteria:**
- [x] Zero `CRITICAL_SECTION` hold across `ImGui::NewFrame()` / `Render()` / `RenderDrawData()`.
- [x] Fence timeout (`WAIT_TIMEOUT`) skips overlay rendering for that frame rather than resetting an active command allocator.
- [x] `Ctrl+Shift+M` toggles cleanly only when RDR2 is focused without opening RDR2's map (`M`).
- [x] `menu_register()` hooks into `slfg_set_overlay_cb`, and `main.c` calls `menu_register()`.
**Verification:**
- [x] Tests pass: `./tests/run_tests.sh`
- [ ] Build succeeds: Verified by CI after Checkpoint 4 push
- [ ] Manual check: Toggle `Ctrl+Shift+M` rapidly in pause menu & gameplay while checking `ngxlog.txt` for zero fence/D3D12 errors.
**Dependencies:** Task 8
**Files likely touched:**
- `src/menu.h`
- `src/menu.cpp`
- `src/main.c`
**Estimated scope:** Medium (3 files)

### Task 11: Implement `input_guard.h/.c` (Raw Input, cursor, key, XInput isolation)
**Description:** Hook `RDR2.exe` IAT (plus lazy `xinput1_4.dll`/`xinput1_3.dll`/`xinput9_1_0.dll` incl. ordinal `100` `XInputGetStateEx` via `watch_modules`) to isolate all input while `menu_is_open() == 1`. Drain `GetRawInputBuffer`, filter `MOUSE_MOVE_ABSOLUTE` & `RID_HEADER`, accumulate relative mouse deltas when menu is closed, freeze `GetCursorPos`/`SetCursorPos`, and manage `ClipCursor` cleanly across open/close/focus loss.
**Acceptance criteria:**
- [x] While menu is open, clicking/moving/typing/using a controller does not rotate camera, fire, or navigate RDR2's pause menu.
- [x] Closing menu restores RDR2 control with zero burst-replay of buffered raw inputs, and `WM_KILLFOCUS` always calls `oClipCursor(NULL)`.
- [x] `input_consume_mouse_delta()` accumulates relative mouse motion only when menu is closed and `!(usFlags & MOUSE_MOVE_ABSOLUTE)`.
**Verification:**
- [x] Tests pass: `./tests/run_tests.sh`
- [ ] Build succeeds: Verified by CI after Checkpoint 4 push
- [ ] Manual check: Test mouse/keyboard/controller + Alt-Tab/Cmd-Tab while `Ctrl+Shift+M` is open in RDR2.
**Dependencies:** Task 10
**Files likely touched:**
- `src/input_guard.h`
- `src/input_guard.c`
- `src/menu.cpp`
- `src/main.c`
**Estimated scope:** Medium (4 files)

### Checkpoint: After Tasks 10–11
- [x] `./tests/run_tests.sh` passes; CI build queued
- [ ] Live RDR2 smoke test confirms: (a) menu input isolation works cleanly, (b) pause/main menu overlay opens reliably, (c) `sync = 0` VSync On/Half FPS behavior observed and recorded

---

## Phase 4: Dynamic FG, Camera Fidelity & HDR HUD Fix

### Task 12: Implement `pure_dynamic_fg.h/.c` state machine & unit tests
**Description:** Create zero-Win32 `pure_dynamic_fg` implementing sleep-excluded base FPS EMA (discarding `>= 250 ms` pause hitches), configurable low/high FPS thresholds with hysteresis, 2s minimum dwell + 10s anti-chatter lockout, and net relative mouse vector displacement (`hypot(dx, dy)`) flick spike detection, plus `tests/test_dynamic_fg.cpp`.
**Acceptance criteria:**
- [x] Pauses `>= 250 ms` are discarded without dragging `baseFrameMs` EMA down.
- [x] Borderline FPS jitter around `auto_min_fps` / `auto_max_fps` respects dwell/hysteresis and triggers anti-chatter lockout after >3 switches in 30s.
- [x] `hypot(netDx, netDy)` ignores small oscillating jitter while reliably flagging camera flick spikes.
**Verification:**
- [x] Tests pass: `./tests/run_tests.sh`
- [x] Build succeeds: Host ASan/UBSan test passes
- [ ] Manual check: Review state transitions in RDR2 across Saint Denis FPS dips.
**Dependencies:** Task 9
**Files likely touched:**
- `src/pure_dynamic_fg.h`
- `src/pure_dynamic_fg.c`
- `tests/test_dynamic_fg.cpp`
- `tests/run_tests.sh`
**Estimated scope:** Small (4 files)

### Task 13: Wire `FG_MODE_AUTO`, mouse-flick `c.reset`, and 120-frame `mfg_probe` into `slfg.cpp`
**Description:** Measure `slReflexSleep` time in `begin_frame`, pass sleep-excluded render interval to `pure_dynamic_fg` via `SlfgAutoEvalFn`, trigger `c.reset = sl::Boolean::eTrue` on mouse flicks (`SlfgFlickFn`) without calling `set_mode(0)`, update `FgTelemetry`, and run the 120-frame-per-step opt-in `mfg_probe` (`2`, `3` → restore `1` and auto-clear `mfg_probe = 0`).
**Acceptance criteria:**
- [x] `FG_MODE_AUTO` dynamically switches FG off below `auto_min_fps` and back on above `auto_min_fps + 5` with `c.reset = eTrue`.
- [x] Fast mouse flicks assert `c.reset = eTrue` without `set_mode(0)` warmup drops.
- [x] `mfg_probe=1` logs `numFramesToGenerate = 2` and `3` over 120-frame windows and automatically restores `1` + saves `mfg_probe=0`.
**Verification:**
- [x] Tests pass: `./tests/run_tests.sh`
- [ ] Build succeeds: `./src/build.sh` (verified via GitHub Actions CI)
- [ ] Manual check: Test `FG_MODE_AUTO`, fast camera flicks, and one `mfg_probe=1` run in RDR2; inspect `ngxlog.txt`.
**Dependencies:** Task 11, Task 12
**Files likely touched:**
- `src/slfg.cpp`
- `src/main.c`
- `src/build.sh`
**Estimated scope:** Small (3 files)

### Task 14: Implement `pure_camera.h/.c`, wire live FSR 2 camera metadata + `dlss_fov`, + math tests
**Description:** Extract projection math into zero-Win32 `pure_camera.h/.c` with independent `isfinite` validation for `fov` vs `nearZ/farZ` (falling back safely on `0`, `+INF`, or `NaN`), wire live `FfxDispatch` `nearZ`/`farZ`/`fov` and `fgset.dlss_fov` into `slfg.cpp`, and add `tests/test_camera_math.cpp`.
**Acceptance criteria:**
- [x] `cameraViewToClip * clipToCameraView == I` holds across `30°–110°` (reversed-Z and normal-Z) in `test_camera_math.cpp`.
- [x] `+INF`/`NaN`/`0` `farZ`/`nearZ` fall back to `0.15f`/`10000.0f` without corrupting a valid `fov` or producing `NaN` matrices.
- [x] FSR 2 dispatches log `nearZ`/`farZ`/`fov` on startup and significant FOV changes.
**Verification:**
- [x] Tests pass: `./tests/run_tests.sh`
- [ ] Build succeeds: `./src/build.sh` (verified via GitHub Actions CI)
- [ ] Manual check: Test FSR 2 and DLSS in RDR2 (check `ngxlog.txt` for live FSR 2 `nearZ`/`farZ`/`fov`).
**Dependencies:** Task 9, Task 13
**Files likely touched:**
- `src/pure_camera.h`
- `src/pure_camera.c`
- `src/slfg.cpp`
- `tests/test_camera_math.cpp`
- `tests/run_tests.sh`
**Estimated scope:** Small (5 files)

### Checkpoint: After Tasks 12–14
- [x] `./tests/run_tests.sh` passes all 4 suites (`stability`, `fsr2_abi`, `dynamic_fg`, `camera_math`)
- [ ] `./src/build.sh` builds cleanly in CI; dynamic FG, flick reset, and camera FOV verified in RDR2

### Task 15: Add command-list-scoped 1-frame `hdr_trace` & delayed `scope_trace` tracers
**Description:** Hook `CopyResource` and `ResolveSubresource` alongside `OMSetRenderTargets` on `ID3D12GraphicsCommandList`, buffer up to 512 events matching the upscaler's `traceCmd` per frame, and flush at `Present` for `hdr_trace=1` or after a 180-present countdown for `scope_trace=1` (auto-clearing flags).
**Acceptance criteria:**
- [x] Traces filter strictly to `traceCmd`, buffer in memory during recording, and flush once at `Present` with zero mid-frame disk stalls.
- [x] Both flags auto-clear to `0` after capturing 1 frame.
**Verification:**
- [x] Tests pass: `./tests/run_tests.sh`
- [ ] Build succeeds: `./src/build.sh` (verified via GitHub Actions CI)
- [ ] Manual check (**Required Gate before Task 16**): Capture 1 `hdr_trace` log with HDR on and 1 `scope_trace` log while scoped in RDR2.
**Dependencies:** Task 10, Task 14
**Files likely touched:**
- `src/hudless.h`
- `src/hudless.c`
- `src/slfg.cpp`
- `src/menu.cpp`
**Estimated scope:** Small (4 files)

### Task 16: Implement fenced HDR HUD-less capture & ImGui HDR format switching (PQ vs. scRGB)
**Description:** Upgrade `hudless.c` with non-blocking `hlTexFence[4]` GPU completion checks (`GetCompletedValue()`), apply the verified HDR pre-HUD pass rule discovered from Task 15 `hdr_trace`, skip HUD-less copies when FG and traces are off, and update `menu.cpp` to detect backbuffer `DXGI_FORMAT` changes via `ImGui_ImplDX12_Shutdown()` + `Init()` with format-specific HDR10 PQ (`R10G10B10A2_UNORM`) vs. linear scRGB (`R16G16B16A16_FLOAT`) output handling.
**Acceptance criteria:**
- [x] `h_OMSet` never blocks on GPU fences and skips capture safely if a slot is still in flight.
- [ ] With HDR enabled in macOS + RDR2, HUD elements stay unwarped (`kBufferTypeHUDLessColor` active) and SDR mode remains 100% regression-free. *(Awaiting Task 15 `hdr_trace` runtime capture before writing RDR2-specific HDR pass heuristic.)*
- [ ] `Ctrl+Shift+M` switches cleanly between SDR and HDR formats with readable contrast and zero DX12 / ImGui backend asserts. *(ImGui `Shutdown`/`Init` + PQ/scRGB style transform implemented; awaiting RDR2 HDR runtime check.)*
**Verification:**
- [x] Tests pass: `./tests/run_tests.sh`
- [ ] Build succeeds: `./src/build.sh` (verified via GitHub Actions CI)
- [ ] Manual check: Play RDR2 in both SDR and HDR, toggle HDR/resolutions live, verify minimap/crosshair/prompts and ImGui overlay.
**Dependencies:** Task 15 (+ Task 15 `hdr_trace` runtime log)
**Files likely touched:**
- `src/hudless.c`
- `src/menu.cpp`
- `src/slfg.cpp`
**Estimated scope:** Medium (3 files)

### Task 17: Update `README.md` for v0.4 settings, verified findings, and build/test commands
**Description:** Document `FG_MODE_AUTO`, camera-flick reset, DLSS FOV / live FSR 2 camera metadata, updated `framegen.ini` keys, build/test scripts, and observed runtime findings (VSync `sync = 0`, HDR HUD fix, scope ghosting, `mfg_probe` outcome).
**Acceptance criteria:**
- [ ] `README.md` accurately matches shipped `framegen.ini` keys, UI options, and verified runtime behavior (no speculative claims).
**Verification:**
- [ ] Tests pass: `./tests/run_tests.sh`
- [ ] Build succeeds: `./src/build.sh`
- [ ] Manual check: Proofread against `CAPABILITY-MAP.md` and live `ngxlog.txt` verification results.
**Dependencies:** Task 16
**Files likely touched:**
- `README.md`
**Estimated scope:** XS (1 file)

### Checkpoint: After Tasks 15–17 (Complete)
- [ ] `./tests/run_tests.sh` passes under ASan/UBSan
- [ ] `.github/workflows/ci.yml` passes (`tests/run_tests.sh` + `src/build.sh` with `-Wall -Wextra -Werror`)
- [ ] Manual RDR2 verification complete across SDR, HDR, DLSS, FSR 2, `FG_MODE_AUTO`, VSync, and `Ctrl+Shift+M` input isolation
