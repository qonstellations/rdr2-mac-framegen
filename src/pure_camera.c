#include "pure_camera.h"
#include <math.h>
#include <string.h>

void pure_camera_resolve(float rawNear, float rawFar, float rawFovRad,
                         float dlssFovDeg, uint32_t outW, uint32_t outH,
                         int depthInverted, PureCameraResult *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);

    float fallbackDeg = isfinite(dlssFovDeg) ? dlssFovDeg : 60.0f;
    if (fallbackDeg < 50.0f) fallbackDeg = 50.0f;
    if (fallbackDeg > 110.0f) fallbackDeg = 110.0f;

    float fov = (isfinite(rawFovRad) && rawFovRad > 0.05f && rawFovRad < 3.0f)
        ? rawFovRad
        : (fallbackDeg * 3.14159265f / 180.0f);

    int validPlanes = isfinite(rawNear) && isfinite(rawFar) &&
                      rawNear > 0.001f && rawFar > rawNear &&
                      (rawFar - rawNear) > 0.01f;
    float nearZ = validPlanes ? rawNear : 0.15f;
    float farZ  = validPlanes ? rawFar : 10000.0f;

    float aspect = outH ? (float)outW / (float)outH : (16.0f / 9.0f);
    float f = 1.0f / tanf(fov * 0.5f);

    float a = depthInverted ? (nearZ / (nearZ - farZ)) : (farZ / (farZ - nearZ));
    float b = depthInverted ? (-farZ * nearZ / (nearZ - farZ)) : (-nearZ * farZ / (farZ - nearZ));

    out->nearZ = nearZ;
    out->farZ = farZ;
    out->fovRad = fov;
    out->aspect = aspect;

    out->viewToClip[0][0] = f / aspect;
    out->viewToClip[1][1] = f;
    out->viewToClip[2][2] = a;
    out->viewToClip[2][3] = 1.0f;
    out->viewToClip[3][2] = b;

    out->clipToView[0][0] = aspect / f;
    out->clipToView[1][1] = 1.0f / f;
    out->clipToView[2][3] = 1.0f / b;
    out->clipToView[3][2] = 1.0f;
    out->clipToView[3][3] = -a / b;
}
