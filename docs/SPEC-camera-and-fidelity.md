# Spec: `camera-and-fidelity`

## Objective

Feed RDR2's live FSR 2 camera parameters (`nearZ`, `farZ`, `fov`) into Streamline's projection matrices with strict `NaN`/`Inf` isolation, give DLSS users manual FOV calibration, and add a command-list-scoped 1-frame scope-pass tracer to diagnose weapon-scope ghosting.

## Tech Stack

- Pure C projection math (`src/pure_camera.h` / `src/pure_camera.c`, tested directly by `tests/test_camera_math.cpp`)
- `src/upscaler_fsr2.c`, `src/upscaler_ngx.c`, `src/slfg.cpp`

## Commands

```sh
./tests/run_tests.sh
./src/build.sh
```

## Design Requirements

1. **FSR 2 Live `nearZ`, `farZ`, `fov` Wiring (`upscaler_fsr2.c` -> `slfg.cpp`):**
   - Populate `UpscalerFrame::{nearZ, farZ, fov}` from `FfxDispatch20` / `FfxDispatch21` inside `FSR_READ`.
   - Log `nearZ`, `farZ`, `fov` on the first 5 dispatches and when `fabsf(fov - lastFov) > 0.02f` (max 1 log/sec).
   - **Independent validation (`pure_camera.c`):**
     - Validate `fov` **independently**: `isfinite(fov) && fov > 0.05f && fov < 3.0f` (radians); if valid use it, else fall back to `fgset.dlss_fov * (PI / 180.0f)`.
     - Validate `nearZ` / `farZ` **independently**: `isfinite(nearZ) && isfinite(farZ) && nearZ > 0.001f && farZ > nearZ && (farZ - nearZ) > 0.01f`; if valid use them, else fall back to `0.15f` / `10000.0f`! (Prevents `+INFINITY` or `0.0f` far planes in reversed-Z from producing `NaN` in `-farZ * nearZ / (nearZ - farZ)` or discarding a valid `fov`.)
2. **DLSS Manual FOV Calibration:**
   - Replace hardcoded `60.0f` in `slfg.cpp` with clamped `fgset.dlss_fov` (`50.0f`–`110.0f`) whenever `UpscalerFrame::fov` is absent/invalid.
   - Expose `DLSS Camera FOV` slider in `Ctrl+Shift+M` (saved in `framegen.ini`).
3. **Command-List-Scoped Scope Ghosting Trace (`scope_trace`):**
   - Triggered from `Ctrl+Shift+M` (with a 180-present countdown ~3s so the player can close the menu and aim down a rifle scope) or via `scope_trace=1` in `framegen.ini`.
   - When active on the next upscaled frame, record the upscaler's `cmdlist` pointer (`traceCmd`) and log **only events matching `traceCmd`** (`OMSetRenderTargets`, `CopyResource`, `ResolveSubresource`) into a fixed 512-entry per-frame trace buffer flushed once at `Present` (zero mid-frame `L()` stalls and zero cross-thread command list noise).

## Boundaries

- **Always:** Validate `isfinite(...)` before computing `tanf(fov / 2)` or `cameraViewToClip`; verify projection inversion accuracy in `tests/test_camera_math.cpp`.
- **Ask first:** Hooking or scanning RDR2 game memory to extract camera view/projection matrices directly.
- **Never:** Allow `0.0f`, `NaN`, or `+INF` from `FfxDispatch` to reach `sl::Constants`.

## Success Criteria

- `tests/test_camera_math.cpp` confirms `cameraViewToClip * clipToCameraView == I` for `30°–110°` (reversed-Z and normal-Z) and confirms `+INF` / `0.0f` / `NaN` inputs safely fall back without producing `NaN` matrices while preserving valid `fov`.
- Live FSR 2 RDR2 logs report exact `nearZ`, `farZ`, and `fov` values (including scope zoom behavior).

## Open Questions

- Does RDR2 pass live `cameraFovAngleVertical` (especially during scope zoom) through `ffxFsr2ContextDispatch`, and does the scope overlay render before `OMSetRenderTargets(backbuffer + DSV)`? (Answered by the first FSR 2 + `scope_trace` run.)
