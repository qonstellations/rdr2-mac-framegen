// slfg.h: C interface to slfg.cpp (Streamline DLSS-G + Reflex + PCL bridge).
#pragma once
#include <stdint.h>
#include <wchar.h>
#include "upscaler.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*SlfgOverlayFn)(void *swapchain, void *queue);
typedef void (*SlfgFlickFn)(int *dx, int *dy);
typedef int  (*SlfgAutoEvalFn)(double rawIntervalMs, double sleepMs, int *outReason);

void slfg_set_logger(void (*f)(const char *));
void slfg_set_overlay_cb(SlfgOverlayFn fn);
void slfg_set_flick_cb(SlfgFlickFn fn);
void slfg_set_auto_eval_cb(SlfgAutoEvalFn fn);

int  slfg_startup(const wchar_t *dir);
int  slfg_active(void);
void slfg_set_device(void *d3d12Device);
void *slfg_wrap_factory(void *factory);
void slfg_on_frame(const UpscalerFrame *f);
void slfg_dlss_paused(int paused);
void slfg_attach_hudless(uint32_t frame_id, void *hudless_tex);

#ifdef __cplusplus
}
#endif
