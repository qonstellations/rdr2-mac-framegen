# Spec: `dynamic-fg-and-flick`

## Objective

Implement automatic, gameplay-aware Frame Generation toggling (`FG_MODE_AUTO`) tailored to RDR2's frame pacing, reduce fast camera-flick frame smearing via relative mouse vector detection (`c.reset`), and include an opt-in multi-frame diagnostic probe (`mfg_probe`) within MetalFX's 2x platform constraint.

## Tech Stack

- Pure C state machine (`src/pure_dynamic_fg.h` / `src/pure_dynamic_fg.c`, tested directly by `tests/test_dynamic_fg.cpp`)
- `src/slfg.cpp` (Streamline options & `c.reset`), `src/input_guard.h` (`input_consume_mouse_delta`)

## Commands

```sh
./tests/run_tests.sh
./src/build.sh
```

## Design Requirements

1. **Sleep-Excluded Base FPS Measurement & Hysteresis (`src/pure_dynamic_fg.c`):**
   - Measure **real render duration** rather than display/VSync-paced interval: record `workMs = frameIntervalMs - lastReflexSleepMs` (excluding `slReflexSleep` time inside `begin_frame`, and **discarding** any `frameIntervalMs >= 250.0` pause/loading hitch rather than clamping it into the EMA).
   - Smooth via EMA (`baseFrameMs = baseFrameMs * 0.9 + workMs * 0.1`, `baseFps = 1000.0 / baseFrameMs`).
   - State machine (`FG_MODE_AUTO`, configurable thresholds):
     - **Low-FPS floor (`auto_min_fps > 0`, default `28`):** Disable FG (`autoPausedReason = 2`) only after `baseFps < auto_min_fps` continuously for `1.5s`; re-enable only after `baseFps >= auto_min_fps + 5` (`33`) continuously for `2.0s`.
     - **High-FPS ceiling (`auto_max_fps > 0`, default `0` disabled):** Disable FG (`autoPausedReason = 3`) after `baseFps >= auto_max_fps` continuously for `2.0s`; re-enable below `auto_max_fps - 5`.
     - **Pacing cap awareness & anti-chatter lockout:** Enforce `>= 2.0s` minimum dwell time between state transitions. If FG toggles `Off <-> On` more than 3 times within 30 seconds (borderline oscillation under MetalFX GPU overhead), latch an anti-chatter cooldown (`10s` hold) so frame pacing stays smooth.
   - Preserve `missed >= 3` pause-menu/cutscene auto-off (`autoPausedReason = 1`), resuming cleanly with `c.reset = eTrue`.
2. **Fast Camera-Flick Mitigation (`c.reset` Only, No `set_mode(0)` Stutter):**
   - `slfg_on_frame` pulls net relative mouse vector displacement `(dx, dy)` via registered `flickFn(&dx, &dy)` (`input_consume_mouse_delta`).
   - Compute vector magnitude `mag = sqrtf((float)dx * dx + (float)dy * dy)` (using *net vector* displacement instead of `sumAbs` avoids false triggers from micro-jitter!).
   - When `fgset.flick_reset != 0` and `mag >= (float)fgset.flick_thresh`, assert `c.reset = sl::Boolean::eTrue` on that frame so MetalFX discards stale optical-flow history rather than smearing two camera angles together—without calling `set_mode(0)` (which causes multi-frame Streamline warmup stutters).
   - *(Deferred/Out of v0.4 default)*: Do **not** inject custom D3D12 compute shaders onto RDR2's `cmdlist` for controller motion-vector reduction unless needed later after testing mouse-flick `c.reset`.
3. **Opt-In Multi-Frame Capability Probe (`mfg_probe=1`):**
   - Default runtime always passes `o.numFramesToGenerate = 1` (`2x`) because Apple's `MTLFXFrameInterpolator` outputs 1 intermediate frame per pair.
   - When `fgset.mfg_probe == 1` (opt-in diagnostic), run a multi-frame test sequence:
     1. Test `numFramesToGenerate = 2` for **120 frames**, logging `slDLSSGSetOptions` `sl::Result`, `slDLSSGGetState::status`, `numFramesActuallyPresented`, and actual QPC presented FPS vs base FPS.
     2. Test `numFramesToGenerate = 3` for **120 frames**, logging the same metrics.
     3. Immediately restore `numFramesToGenerate = 1`, clear `fgset.mfg_probe = 0`, and call `config_save()`.

## Boundaries

- **Always:** Assert `c.reset = sl::Boolean::eTrue` on every `FG Off -> On` transition and every camera-flick spike; test `pure_dynamic_fg.c` directly in `tests/test_dynamic_fg.cpp`.
- **Ask first:** Introducing GPU compute passes onto RDR2's command list for controller-only flick detection.
- **Never:** Clamp pause hitches (`>= 250 ms`) into the FPS EMA; use `set_mode(0)` per-flick (causes warmup drops).

## Success Criteria

- `tests/test_dynamic_fg.cpp` verifies: (a) hitches `>= 250 ms` are discarded without dragging EMA down, (b) jitter around threshold never toggles faster than dwell/lockout rules, (c) `hypot(netDx, netDy)` ignores small oscillating jitter while triggering on spikes.
- `mfg_probe=1` definitively proves over 120-frame windows whether CrossOver/D3DMetal rejects or clamps `numFramesToGenerate > 1`.

## Open Questions

- Resolved: `Ctrl+Shift+M` remains the sole shortcut; default low-FPS auto-off starts at `28 FPS` (re-enable `>= 33 FPS`), tunable in `Ctrl+Shift+M` and `framegen.ini`.
