#include <cassert>
#include <cmath>
#include <cstdio>
#include <limits>
#include "pure_camera.h"

static void assert_identity_product(const PureCameraResult &c) {
    for (int r = 0; r < 4; r++) {
        for (int col = 0; col < 4; col++) {
            float sum = 0.0f;
            for (int k = 0; k < 4; k++) {
                sum += c.viewToClip[r][k] * c.clipToView[k][col];
            }
            float expect = (r == col) ? 1.0f : 0.0f;
            assert(std::isfinite(sum));
            assert(std::fabs(sum - expect) < 1e-4f);
        }
    }
}

static void test_projection_inversion_across_fov_and_depth_modes(void) {
    const float fovs[] = { 30.0f, 50.0f, 60.0f, 75.0f, 90.0f, 110.0f };
    for (float deg : fovs) {
        float rad = deg * 3.14159265f / 180.0f;
        for (int inv = 0; inv <= 1; inv++) {
            PureCameraResult r{};
            pure_camera_resolve(0.15f, 10000.0f, rad, 60.0f, 2560, 1440, inv, &r);
            assert(std::fabs(r.fovRad - rad) < 1e-5f);
            assert(std::fabs(r.nearZ - 0.15f) < 1e-5f);
            assert(std::fabs(r.farZ - 10000.0f) < 1e-3f);
            assert_identity_product(r);
        }
    }
}

static void test_nan_inf_zero_fallbacks_preserve_independent_fov(void) {
    const float inf = std::numeric_limits<float>::infinity();
    const float nan = std::numeric_limits<float>::quiet_NaN();

    // Infinite farZ must NOT produce NaN or discard a valid live fov!
    PureCameraResult r1{};
    pure_camera_resolve(0.15f, inf, 1.2f, 65.0f, 1920, 1080, 1, &r1);
    assert(std::fabs(r1.fovRad - 1.2f) < 1e-5f);
    assert(std::fabs(r1.nearZ - 0.15f) < 1e-5f);
    assert(std::fabs(r1.farZ - 10000.0f) < 1e-3f);
    assert_identity_product(r1);

    // Zero nearZ + NaN fov fall back cleanly to defaults & clamped dlssFovDeg.
    PureCameraResult r2{};
    pure_camera_resolve(0.0f, 1000.0f, nan, 85.0f, 0, 0, 1, &r2);
    float expectRad = 85.0f * 3.14159265f / 180.0f;
    assert(std::fabs(r2.fovRad - expectRad) < 1e-5f);
    assert(std::fabs(r2.nearZ - 0.15f) < 1e-5f);
    assert(std::fabs(r2.farZ - 10000.0f) < 1e-3f);
    assert(std::fabs(r2.aspect - (16.0f / 9.0f)) < 1e-5f);
    assert_identity_product(r2);

    // Out-of-range dlssFovDeg clamps cleanly.
    PureCameraResult r3{};
    pure_camera_resolve(0.0f, 0.0f, 0.0f, 200.0f, 1920, 1080, 0, &r3);
    assert(std::fabs(r3.fovRad - (110.0f * 3.14159265f / 180.0f)) < 1e-5f);
    assert_identity_product(r3);
}

int main(void) {
    test_projection_inversion_across_fov_and_depth_modes();
    test_nan_inf_zero_fallbacks_preserve_independent_fov();
    std::printf("test_camera_math: ALL PASSED\n");
    return 0;
}
