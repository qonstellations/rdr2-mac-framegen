// hudless.h: pre-HUD backbuffer capture and RTV tracking.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void hudless_device(void *any);
void hudless_present(void *backbuffer);
void hudless_eval(void *cmd, uint32_t frame_id, int fg_active);
void hudless_on_resize(void);

#ifdef __cplusplus
}
#endif
