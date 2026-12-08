// pure_dynamic_fg.h: pure C auto-dynamic FPS hysteresis and flick vector detector.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int enabled;
    int reason;            // 0=active, 2=low-fps, 3=high-fps
    int emaInit;
    double baseFrameMs;
    double lowMs;
    double highMs;
    double recoverMs;
    double lastSwitchMs;
    double lockoutUntilMs;
    double switchTimes[4];
    int switchCount;
    int switchHead;
} PureDynamicFg;

void pure_dynamic_fg_init(PureDynamicFg *st);
int  pure_dynamic_fg_step(PureDynamicFg *st, double rawIntervalMs, double sleepMs,
                          int autoMinFps, int autoMaxFps, double nowMs, int *outReason);
double pure_dynamic_fg_fps(const PureDynamicFg *st);
int  pure_flick_should_reset(int netDx, int netDy, int flickThresh);

#ifdef __cplusplus
}
#endif
