# Spec: `hdr-hud-fix`

## Objective

Enable clean HUD-less frame capture (`kBufferTypeHUDLessColor`) and color-accurate Dear ImGui overlay rendering in RDR2 with HDR enabled, while fixing HUD-less texture fence lifetime, RTV table saturation, and resize/device invalidation hazards across both SDR and HDR.

## Tech Stack

- D3D12 (`ID3D12Device`, `ID3D12GraphicsCommandList`, `ID3D12Fence`, `DXGI_FORMAT`)
- Streamline `kBufferTypeHUDLessColor` (`sl::ResourceTag`)
- Dear ImGui `v1.91.9` (`imgui_impl_dx12`)

## Commands

```sh
./tests/run_tests.sh
./src/build.sh
```

## Two-Phase Design (Diagnostic First -> Verified HDR Implementation)

1. **Core HUD-Less Reliability (`hudless.c`, applies to SDR & HDR):**
   - **Sequence-evicting `pure_rtv` cache:** Reject `h == 0`. Track `uint64_t seq` per slot; when all `65536` slots are occupied (e.g., long sessions or HDR toggles recreating RTVs), evict the lowest-`seq` slot instead of dropping new RTVs or corrupting unrelated entries.
   - **Resize & Device Invalidation:** On `ResizeBuffers` / `ResizeBuffers1` / `SetFullscreenState` / device switch, clear `hlBack[4]`, drain pending `hlReady`, and defer releasing `hlTex[4]` until fence completion.
   - **Non-Blocking Fenced `hlTex[4]` Rotation:** Record `hlTexFence[slot]` signaled at `Present` on `gameQueue`. Inside `h_OMSet`, check `fence->GetCompletedValue() < hlTexFence[slot]`—**never block on `cmdlist` recording**; if the target slot is still in flight on the GPU, try the next free slot or cleanly skip capture for that frame.
   - **No-op when FG is off:** Skip `hl_capture` barriers/copies unless `(fgOn || fgset.hdr_trace || fgset.scope_trace)`.
   - **Explicit state assumption (no state-query API exists in D3D12):** Document that `hl_capture` transitions `bb` from `RENDER_TARGET -> COPY_SOURCE -> RENDER_TARGET` immediately before `oOMSet`; support an INI-selectable state flag (`hdr_hud_pre_state`) if `hdr_trace` shows RDR2 binds the HDR target in `PRESENT`/`COMMON` before `OMSetRenderTargets`.

2. **Phase A — Command-List-Scoped 1-Frame HDR Pass Tracer (`hdr_trace`):**
   - Triggered via `hdr_trace=1` in `framegen.ini` or the `Ctrl+Shift+M` button; auto-clears `hdr_trace = 0` at `Present`.
   - Captures `traceCmd` from `slfg_on_frame`, buffers up to 512 `OMSetRenderTargets` / `CopyResource` / `ResolveSubresource` events belonging strictly to `traceCmd` (logging RT resource ptrs, dimensions, `DXGI_FORMAT`, `isBackbuffer`, `hasDSV`, DSV format), and flushes to `ngxlog.txt` once at `Present`.
   - Confirms exact HDR swapchain format (`R10G10B10A2_UNORM` vs `R16G16B16A16_FLOAT`) and the exact pre-HUD pass boundary.

3. **Phase B — HDR HUD-Less Capture & Dear ImGui HDR Color-Space Handling:**
   - **HDR HUD-less matching (`hudless.c`):** Add the HDR pre-HUD pass rule discovered from Phase A (while keeping SDR `backbuffer + DSV` on `R8G8B8A8_UNORM` unchanged). Verify D3DMetal `kBufferTypeHUDLessColor` accepts the HDR `hlTex` format directly (or flag whether format conversion is required before adding any extra pass).
   - **Dear ImGui DX12 format recreation (`menu.cpp`):**
     - Track `menuFormat` alongside `menuDevice`. When `bb->GetDesc().Format != menuFormat`, wait safely on the 3-slot menu fence, call **`ImGui_ImplDX12_Shutdown()`** (NOT `InvalidateDeviceObjects()` alone, which asserts in `v1.91.9` because `io.BackendRendererUserData` remains non-null), and re-call `ImGui_ImplDX12_Init(..., newFormat, ...)`.
     - **Format-specific HDR output:** Distinguish **`DXGI_FORMAT_R10G10B10A2_UNORM`** (HDR10 ST.2084 PQ / Rec.2020) from **`DXGI_FORMAT_R16G16B16A16_FLOAT`** (linear scRGB Rec.709, `1.0` = 80 nits) rather than treating both identically; apply the appropriate shader/color conversion for the detected format so the menu isn't blown out or washed out.

## Boundaries

- **Always:** Preserve SDR `backbuffer + DSV` HUD-less behavior untouched; call `ImGui_ImplDX12_Shutdown()` before re-initializing `ImGui_ImplDX12_Init()` on format change; never block inside `h_OMSet`.
- **Ask first:** Adding an extra GPU compute/pixel pass per frame if D3DMetal rejects native HDR `kBufferTypeHUDLessColor`.
- **Never:** Hardcode an unverified HDR render-pass offset before reading a real `hdr_trace` log from RDR2.

## Success Criteria

- `pure_rtv` tests confirm sequence-based eviction never drops new swapchain RTVs or corrupts active slots.
- `hdr_trace=1` logs RDR2's exact HDR swapchain format and HUD composite pass in 1 frame with zero stutter.
- With HDR enabled in macOS + RDR2, HUD elements stay sharp/unwarped and `Ctrl+Shift+M` renders with readable contrast and zero DX12 validation/format errors.

## Open Questions

- Which HDR backbuffer format (`R10G10B10A2_UNORM` vs `R16G16B16A16_FLOAT`) and HUD pass structure does RDR2 use under CrossOver/D3DMetal on your Mac? (Answered directly by Phase A `hdr_trace`.)
