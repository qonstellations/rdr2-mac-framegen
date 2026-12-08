# Spec: `menu-and-input`

## Objective

Make the Dear ImGui `Ctrl+Shift+M` overlay crash-safe and flicker-free across threads and DX12 waits, completely isolate RDR2 keyboard/mouse/gamepad input while the menu is open, and expose RDR2-specific controls + live telemetry backed by a robust `framegen.ini` parser.

## Tech Stack

- Dear ImGui `v1.91.9` (`imgui_impl_win32`, `imgui_impl_dx12`)
- Win32 window message subclassing, `config.h` (`FgSettings`, `FgTelemetry`), and `hooks.h` (IAT + ordinal-safe EAT hooks)

## Commands

```sh
./tests/run_tests.sh
./src/build.sh
```

## Module Boundary Interface (`src/menu.h` & `src/input_guard.h`)

```c
// src/menu.h
void menu_register(void);                     // registers menu_present via slfg_set_overlay_cb
void menu_present(void *swapchain, void *queue);
int  menu_is_open(void);

// src/input_guard.h
void input_guard_install(void);               // hooks RDR2.exe IAT + loaded input DLLs; deferred hook for lazy XInput
void input_guard_on_module(HMODULE mod, const wchar_t *name); // called by watch_modules for lazy xinput*.dll
void input_set_focus(int focused);            // releases ClipCursor on focus loss
void input_consume_mouse_delta(int *dx, int *dy); // net relative mouse delta since last call
```

## Design Requirements

1. **Deadlock-Free ImGui Synchronization (`src/menu.cpp`):**
   - **Never hold `CRITICAL_SECTION` across `ImGui::NewFrame()` / `Render()` / `RenderDrawData()`** (which risks cross-thread `SendMessage` deadlock if `wnd_proc` blocks on the same lock).
   - Instead, `wnd_proc` appends raw `(HWND, UINT, WPARAM, LPARAM)` events to a tiny bounded event ring under a minimal `CRITICAL_SECTION msgLock` (microseconds, no Win32/ImGui calls inside). On the Present thread, `menu_present` drains that queue into `ImGui_ImplWin32_WndProcHandler`, then builds & renders ImGui solely on the Present thread.
   - When `open` transitions `true -> false`: clear `io.MouseDrawCursor = false`, call `io.ClearInputKeys()`, and restore cursor clip state.
2. **Safe DX12 Wait & Descriptor Initialization (`src/menu.cpp`):**
   - Create a real Win32 event `fenceEvt = CreateEventW(NULL, FALSE, FALSE, NULL)`. Before `alloc[s]->Reset()`, check `fence->GetCompletedValue() < fenceVal[s]`; if waiting via `WaitForSingleObject(fenceEvt, 500)` returns `WAIT_TIMEOUT` and `GetCompletedValue() < fenceVal[s]`, **skip rendering the overlay for this frame** (never reset an in-flight command allocator!).
   - Check `SUCCEEDED(bb->GetDevice(IID_PPV_ARGS(&dev)))` before using `dev`.
   - Zero-initialize all D3D12 structs (`= {}`) for `-Wall -Wextra -Werror`.
   - Remove `getenv("FG_MENU_OPEN")`.
3. **Foreground-Only `Ctrl+Shift+M` Hotkey & Clean Key Consumption:**
   - Keep `Ctrl+Shift+M` as the sole shortcut (no separate FG toggle hotkey); check `GetForegroundWindow() == wnd` before toggling.
   - Consume the `Ctrl+Shift+M` press inside `wnd_proc` (`WM_KEYDOWN`/`WM_SYSKEYDOWN`/`WM_CHAR` when `(GetKeyState(VK_CONTROL) & 0x8000) && (GetKeyState(VK_SHIFT) & 0x8000)` matches `'M'`) so RDR2 never opens the map when toggling the overlay! Keep `oGetAsyncKeyState` polling only as fallback if RDR2 didn't dispatch `WM_KEYDOWN` (using edge tracking).
   - Check `GWLP_WNDPROC` safely without tearing off third-party overlays (Steam/Social Club) that may chain above us.
4. **Complete Input Isolation While `menu_is_open() == 1` (`src/input_guard.c`):**
   - Hook `RDR2.exe` IAT (plus `user32.dll` EAT where needed, while ensuring `menu.cpp` / `ImGui_ImplWin32` calls saved `oGetCursorPos` / `oGetKeyState` / `oGetAsyncKeyState` if EAT-hooked—or prefer hooking `RDR2.exe` + engine DLLs' IATs so `version.dll` itself stays untouched!).
   - APIs intercepted:
     - **`GetRawInputData`:** Pass through `pData == NULL` size queries untouched. On `RID_INPUT` with `pData != NULL`:
       - When `!(raw->data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)` and `!menu_is_open()`, accumulate relative `lLastX` / `lLastY` atomically (only on `RID_INPUT`, never `RID_HEADER`).
       - When `menu_is_open()`, leave `pcbSize` valid, zero mouse `lLastX`/`lLastY`/`usButtonFlags`/`usButtonData`, and suppress keyboard `MakeCode`/`VKey` (e.g. set `Flags = RI_KEY_BREAK` or return `0` bytes / suppressed event cleanly without fabricating `VKey=0` key-downs).
     - **`GetRawInputBuffer`:** Always call `oGetRawInputBuffer` to drain the kernel queue (preventing input burst when menu closes); if `menu_is_open()`, return `0` events after draining; if closed, accumulate relative mouse `RID_INPUT` entries.
     - **`GetAsyncKeyState` / `GetKeyState` / `GetKeyboardState`:** Return `0` (clear `pKeyState`) to RDR2 while `menu_is_open()`.
     - **`GetCursorPos` / `SetCursorPos`:** While `menu_is_open()`, `GetCursorPos` returns `savedGameCursorPos` (captured when menu opened) and `SetCursorPos` becomes a no-op (prevents RDR2's camera-centering loop from fighting the menu cursor).
     - **`ClipCursor`:** Save the latest `lpRect` passed by RDR2 (`hasGameClip` + `lastGameClipRect`) even while menu is open. Call `oClipCursor(NULL)` when opening the menu OR on focus loss (`WM_KILLFOCUS` / `WM_ACTIVATEAPP(FALSE)`). Restore `lastGameClipRect` only when RDR2 is focused AND the menu closes!
     - **`XInputGetState` + ordinal `100` (`XInputGetStateEx`):** Hook loaded `xinput1_4.dll`, `xinput1_3.dll`, `xinput9_1_0.dll` (and catch lazy loads via `watch_modules`); zero `XINPUT_STATE` / return `ERROR_SUCCESS` with empty buttons/axes while `menu_is_open()`.
5. **INI Parser & UI (`src/config.c` + `src/menu.cpp`):**
   - Line-based INI parser (`fgets` + `strchr('=')`) skipping blank/`#`/`;` lines, parsing ints and floats (`strtof`), clamping all ranges (`dlss_fov` `[50..110]`, `auto_min_fps` `[0..120]`, `auto_max_fps` `[0..240]`, `flick_thresh` `[20..2000]`), and honoring legacy `framegen=0/1` when `fg_mode` is absent.
   - UI exposes: `FG Mode` (`Off` / `On 2x` / `Auto-Dynamic 2x`), `Native resolution`, `HUD fix`, `VSync bypass`, `Auto min/max FPS`, `Flick reset` + threshold slider, `DLSS FOV` slider, **Live Telemetry** section (`telemetry_snapshot`), and one-click `Capture 1-Frame HDR Trace` / `Capture Scope Trace` buttons.

## Boundaries

- **Always:** Drain `GetRawInputBuffer` when menu is open; call `oClipCursor(NULL)` on focus loss; run ImGui backend calls strictly on Present thread.
- **Ask first:** Changing `Ctrl+Shift+M` default menu toggle.
- **Never:** Leak `SetCursorPos`/`ClipCursor` fights to macOS when unfocused; break `ImGui_ImplWin32`'s own cursor coordinate reads.

## Success Criteria

- Opening `Ctrl+Shift+M` cleanly isolates mouse, keyboard, Raw Input, and XInput from RDR2; closing restores RDR2 control without burst-replay of held keys/clicks.
- `Ctrl+Shift+M` ignores presses when RDR2 is not the foreground window and never toggles RDR2's map (`M`) upon opening.
- Zero deadlocks or GPU allocator resets under rapid menu toggling/resizing.

## Open Questions

- Resolved: keeping `Ctrl+Shift+M` only (no separate quick FG hotkey); default `auto_min_fps = 28` (re-enable `33`).
