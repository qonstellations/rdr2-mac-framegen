// input_guard.h: Win32/RawInput/XInput isolation while overlay is open + mouse flick delta.
#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

void input_guard_install(void);
void input_guard_on_module(HMODULE mod, const wchar_t *path);
void input_guard_set_open(int is_open);
void input_guard_set_focus(int focused);
void input_guard_begin_mod_ui(void);
void input_guard_end_mod_ui(void);
void input_guard_consume_mouse_delta(int *dx, int *dy);

SHORT input_guard_real_async_key(int vkey);
SHORT input_guard_real_key_state(int vkey);

#ifdef __cplusplus
}
#endif
