#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <wchar.h>

// Must be compiled with -fshort-wchar (or Windows x64 target) so wchar_t is 2 bytes.
_Static_assert(sizeof(wchar_t) == 2, "Windows x64 ABI requires 2-byte wchar_t");

typedef struct { int type, format; uint32_t width, height, depth, mips, flags; } FfxResDesc;
typedef struct { void *resource; FfxResDesc desc; int state; char isDepth; uint64_t descriptorData; } FfxRes20;
typedef struct { void *resource; wchar_t name[64]; FfxResDesc desc; int state; char isDepth; uint64_t descriptorData; } FfxRes21;

#define FFX_DISPATCH(R) struct { void *cmd; R color, depth, mvecs, exposure, reactive, tc, output; \
    float jitterX, jitterY, mvScaleX, mvScaleY; uint32_t renderW, renderH; char sharpen; float sharpness, \
    frameMs, preExposure; char reset; float nearZ, farZ, fov; }

typedef FFX_DISPATCH(FfxRes20) FfxDispatch20;
typedef FFX_DISPATCH(FfxRes21) FfxDispatch21;

_Static_assert(sizeof(FfxRes21) - sizeof(FfxRes20) == 128, "FSR 2.1 adds 64 UTF-16 wchars");
_Static_assert(offsetof(FfxDispatch21, nearZ) > offsetof(FfxDispatch21, reset), "nearZ follows reset");
_Static_assert(offsetof(FfxDispatch21, farZ) == offsetof(FfxDispatch21, nearZ) + 4, "farZ follows nearZ");
_Static_assert(offsetof(FfxDispatch21, fov) == offsetof(FfxDispatch21, farZ) + 4, "fov follows farZ");
_Static_assert(offsetof(FfxDispatch20, fov) + 4 < offsetof(FfxDispatch21, fov), "2.1 dispatch shifts camera fields");

static int fsr_fits(const FfxResDesc *c, uint32_t w, uint32_t h) {
    return w && h && w <= 16384u && h <= 16384u && c->width == w && c->height == h;
}

int main(void) {
    FfxResDesc ok = { .width = 1920, .height = 1080 };
    FfxResDesc zero = { .width = 0, .height = 0 };
    FfxResDesc huge = { .width = 32768, .height = 1080 };

    assert(fsr_fits(&ok, 1920, 1080) == 1);
    assert(fsr_fits(&ok, 1280, 720) == 0);
    assert(fsr_fits(&zero, 0, 0) == 0);
    assert(fsr_fits(&huge, 32768, 1080) == 0);
    printf("test_fsr2_abi: ALL PASSED\n");
    return 0;
}
