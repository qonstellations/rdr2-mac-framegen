// pure_camera.h: pure C camera parameter validation and projection math.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    float nearZ;
    float farZ;
    float fovRad;
    float aspect;
    float viewToClip[4][4];
    float clipToView[4][4];
} PureCameraResult;

void pure_camera_resolve(float rawNear, float rawFar, float rawFovRad,
                         float dlssFovDeg, uint32_t outW, uint32_t outH,
                         int depthInverted, PureCameraResult *out);

#ifdef __cplusplus
}
#endif
