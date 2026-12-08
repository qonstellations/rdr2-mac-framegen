// hudless.h: pre-HUD backbuffer capture, RTV tracking, and 1-frame pass tracers.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void hudless_device(void *any);
void hudless_present(void *backbuffer);
void hudless_eval(void *cmd, uint32_t frame_id, int fg_active);
void hudless_on_resize(void);
void hudless_arm_scope_delay(int delay_presents);
void hudless_flush_trace(void *queue, unsigned sc_w, unsigned sc_h, unsigned sc_fmt);

#ifdef __cplusplus
}
#endif
