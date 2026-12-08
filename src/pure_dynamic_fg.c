#include "pure_dynamic_fg.h"
#include <math.h>
#include <string.h>

void pure_dynamic_fg_init(PureDynamicFg *st) {
    if (!st) return;
    memset(st, 0, sizeof *st);
    st->enabled = 1;
    st->reason = 0;
    st->baseFrameMs = 33.3;
    st->lastSwitchMs = -10000.0;
}

double pure_dynamic_fg_fps(const PureDynamicFg *st) {
    if (!st || st->baseFrameMs <= 0.0) return 0.0;
    return 1000.0 / st->baseFrameMs;
}

static void record_switch(PureDynamicFg *st, int newEnabled, int newReason, double nowMs) {
    st->enabled = newEnabled;
    st->reason = newReason;
    st->lowMs = 0.0;
    st->highMs = 0.0;
    st->recoverMs = 0.0;
    st->lastSwitchMs = nowMs;

    st->switchTimes[st->switchHead] = nowMs;
    st->switchHead = (st->switchHead + 1) % 4;
    if (st->switchCount < 4) st->switchCount++;
    if (st->switchCount == 4) {
        double oldest = st->switchTimes[st->switchHead];
        if ((nowMs - oldest) <= 30000.0) {
            st->lockoutUntilMs = nowMs + 10000.0;
        }
    }
}

int pure_dynamic_fg_step(PureDynamicFg *st, double rawIntervalMs, double sleepMs,
                          int autoMinFps, int autoMaxFps, double nowMs, int *outReason) {
    if (!st) return 1;
    if (rawIntervalMs > 0.0 && rawIntervalMs < 250.0) {
        double workMs = rawIntervalMs - (sleepMs > 0.0 ? sleepMs : 0.0);
        if (workMs < 0.5) workMs = 0.5;
        if (!st->emaInit) {
            st->baseFrameMs = workMs;
            st->emaInit = 1;
        } else {
            st->baseFrameMs = st->baseFrameMs * 0.9 + workMs * 0.1;
        }

        double fps = 1000.0 / st->baseFrameMs;
        int canSwitch = (nowMs >= st->lockoutUntilMs) && ((nowMs - st->lastSwitchMs) >= 2000.0);

        if (st->enabled) {
            if (autoMinFps > 0 && fps < (double)autoMinFps) {
                st->lowMs += rawIntervalMs;
                st->highMs = 0.0;
                if (canSwitch && st->lowMs >= 1500.0) record_switch(st, 0, 2, nowMs);
            } else if (autoMaxFps > 0 && fps >= (double)autoMaxFps) {
                st->highMs += rawIntervalMs;
                st->lowMs = 0.0;
                if (canSwitch && st->highMs >= 2000.0) record_switch(st, 0, 3, nowMs);
            } else {
                st->lowMs = 0.0;
                st->highMs = 0.0;
            }
        } else {
            int floorOk = (autoMinFps <= 0) || (fps >= (double)autoMinFps + 5.0);
            int ceilOk = (autoMaxFps <= 0) || (fps <= (double)autoMaxFps - 5.0);
            if (floorOk && ceilOk) {
                st->recoverMs += rawIntervalMs;
                if (canSwitch && st->recoverMs >= 2000.0) record_switch(st, 1, 0, nowMs);
            } else {
                st->recoverMs = 0.0;
            }
        }
    }
    if (outReason) *outReason = st->reason;
    return st->enabled;
}

int pure_flick_should_reset(int netDx, int netDy, int flickThresh) {
    if (flickThresh <= 0) return 0;
    double d2 = (double)netDx * (double)netDx + (double)netDy * (double)netDy;
    double t = (double)flickThresh;
    return d2 >= (t * t);
}
