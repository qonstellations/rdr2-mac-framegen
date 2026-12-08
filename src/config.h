// config.h: RDR2 settings (framegen.ini) and thread-safe telemetry snapshot.
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <wchar.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    FG_MODE_OFF = 0,
    FG_MODE_ON = 1,
    FG_MODE_AUTO = 2
} FgMode;

typedef struct {
    int fg_mode;          // 0=off, 1=on (2x), 2=auto-dynamic (2x)
    int native;           // 0=game upscaler res, 1=100% native render res
    int hudfix;           // 1=capture HUD-less color, 0=off
    int vsync_bypass;     // 1=force sync=0 when FG active
    int auto_min_fps;     // default 28 (0 = disable floor)
    int auto_max_fps;     // default 0 (0 = disable ceiling)
    int flick_reset;      // 1=assert reset on fast camera flicks
    int flick_thresh;     // default 180 raw relative counts/frame
    float dlss_fov;       // default 60.0f degrees [50.0, 110.0]
    int hdr_trace;        // 1=one-shot HDR pass dump, auto-clears to 0
    int scope_trace;      // 1=one-shot scope pass dump (after delay), auto-clears to 0
    int mfg_probe;        // 1=one-shot 120-frame probe per multiplier, auto-clears to 0
} FgSettings;

typedef struct {
    char upscaler[16];    // "DLSS", "FSR2", "None"
    uint32_t renderW, renderH, outW, outH;
    float baseFps;        // smoothed sleep-excluded real-frame FPS
    float presentedFps;   // smoothed Present FPS
    uint32_t slStatus;    // last DLSSGState.status
    int fgActive;         // current Streamline DLSS-G on/off
    int autoPausedReason; // 0=none, 1=no-upscaler, 2=low-fps, 3=high-fps
    int hudlessActive;    // 1 if HUD-less copy captured on last active frame
    uint64_t vramMB;      // last DLSSGState.estimatedVRAMUsageInBytes >> 20
} FgTelemetry;

extern FgSettings fgset;

void config_defaults(FgSettings *s);
void config_clamp(FgSettings *s);
void config_parse_stream(FILE *f, FgSettings *s);
void config_write_stream(FILE *f, const FgSettings *s);

void config_init(const wchar_t *dir);
void config_load(void);
void config_save(void);
void config_snapshot(FgSettings *out);
void config_apply(const FgSettings *in);

void telemetry_update_upscaler(const char *name, uint32_t rw, uint32_t rh,
                               uint32_t ow, uint32_t oh, float baseFps);
void telemetry_update_present(float presentedFps, int fgActive, int autoReason,
                              int hudlessActive, uint32_t slStatus, uint64_t vramMB);
void telemetry_snapshot(FgTelemetry *out);

#ifdef __cplusplus
}
#endif
