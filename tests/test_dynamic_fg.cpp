#include <cassert>
#include <cmath>
#include <cstdio>
#include "pure_dynamic_fg.h"

static void test_hitches_discarded_without_skewing_ema(void) {
    PureDynamicFg st;
    pure_dynamic_fg_init(&st);
    int rsn = -1;
    double t = 0.0;

    // Steady 40 FPS (25 ms work + 2 ms sleep = 27 ms interval).
    for (int i = 0; i < 40; i++) {
        t += 27.0;
        assert(pure_dynamic_fg_step(&st, 27.0, 2.0, 28, 0, t, &rsn) == 1);
        assert(rsn == 0);
    }
    assert(std::fabs(pure_dynamic_fg_fps(&st) - 40.0) < 0.5);

    // Inject huge pause/loading hitches (>= 250 ms) -> must be ignored cleanly.
    for (int i = 0; i < 5; i++) {
        t += 500.0;
        assert(pure_dynamic_fg_step(&st, 500.0, 0.0, 28, 0, t, &rsn) == 1);
    }
    assert(std::fabs(pure_dynamic_fg_fps(&st) - 40.0) < 0.5);
}

static void test_hysteresis_floor_ceiling_and_anti_chatter(void) {
    PureDynamicFg st;
    pure_dynamic_fg_init(&st);
    int rsn = 0;
    double t = 0.0;

    // Warm up at 35 FPS.
    for (int i = 0; i < 30; i++) {
        t += 28.5;
        assert(pure_dynamic_fg_step(&st, 28.5, 0.0, 28, 0, t, &rsn) == 1);
    }

    // Dip to 24 FPS (~41.6 ms) for 1.2s -> must NOT turn off before 1.5s.
    for (int i = 0; i < 25; i++) {
        t += 41.6;
        assert(pure_dynamic_fg_step(&st, 41.6, 0.0, 28, 0, t, &rsn) == 1);
    }
    // Continue for another 1.0s -> turns off (reason 2).
    int off = 0;
    for (int i = 0; i < 30; i++) {
        t += 41.6;
        if (pure_dynamic_fg_step(&st, 41.6, 0.0, 28, 0, t, &rsn) == 0) {
            off = 1;
            assert(rsn == 2);
            break;
        }
    }
    assert(off == 1);

    // Recover to 30 FPS (between 28 and 33 deadband) -> must stay OFF due to hysteresis!
    for (int i = 0; i < 100; i++) {
        t += 33.3;
        assert(pure_dynamic_fg_step(&st, 33.3, 0.0, 28, 0, t, &rsn) == 0);
    }

    // Recover to 38 FPS (> 33) -> turns back ON after 2.0s dwell!
    int on = 0;
    for (int i = 0; i < 120; i++) {
        t += 26.3;
        if (pure_dynamic_fg_step(&st, 26.3, 0.0, 28, 0, t, &rsn) == 1) {
            on = 1;
            assert(rsn == 0);
            break;
        }
    }
    assert(on == 1);

    // High-FPS ceiling test: autoMaxFps = 60 -> disable at 70 FPS (~14.2 ms).
    int highOff = 0;
    for (int i = 0; i < 200; i++) {
        t += 14.2;
        if (pure_dynamic_fg_step(&st, 14.2, 0.0, 28, 60, t, &rsn) == 0) {
            highOff = 1;
            assert(rsn == 3);
            break;
        }
    }
    assert(highOff == 1);

    // Rapid repeated flip attempts trigger 10s anti-chatter lockout after 4 switches in 30s.
    PureDynamicFg chat;
    pure_dynamic_fg_init(&chat);
    double ct = 0.0;
    int switches = 0, prev = 1;
    for (int cyc = 0; cyc < 3; cyc++) {
        for (int i = 0; i < 80; i++) {
            ct += 45.0;
            int cur = pure_dynamic_fg_step(&chat, 45.0, 0.0, 28, 0, ct, &rsn);
            if (cur != prev) { switches++; prev = cur; }
        }
        for (int i = 0; i < 120; i++) {
            ct += 22.0;
            int cur = pure_dynamic_fg_step(&chat, 22.0, 0.0, 28, 0, ct, &rsn);
            if (cur != prev) { switches++; prev = cur; }
        }
    }
    assert(switches == 4);
    assert(chat.lockoutUntilMs > ct);
    // While locked out (< 10s from 4th switch), state must remain frozen even under extreme FPS.
    int lockedState = prev;
    while (ct + 45.0 < chat.lockoutUntilMs) {
        ct += 45.0;
        assert(pure_dynamic_fg_step(&chat, 45.0, 0.0, 28, 0, ct, &rsn) == lockedState);
    }
}

static void test_flick_vector_ignores_small_jitter(void) {
    assert(pure_flick_should_reset(10, -10, 180) == 0);
    assert(pure_flick_should_reset(179, 0, 180) == 0);
    assert(pure_flick_should_reset(180, 0, 180) == 1);
    assert(pure_flick_should_reset(-130, 130, 180) == 1);  // hypot = 183.8 >= 180
    assert(pure_flick_should_reset(5000, 5000, 0) == 0);
}

int main(void) {
    test_hitches_discarded_without_skewing_ema();
    test_hysteresis_floor_ceiling_and_anti_chatter();
    test_flick_vector_ignores_small_jitter();
    std::printf("test_dynamic_fg: ALL PASSED\n");
    return 0;
}
