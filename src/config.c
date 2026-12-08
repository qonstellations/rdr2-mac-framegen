#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "config.h"
#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
static SRWLOCK cfgLock = SRWLOCK_INIT;
static SRWLOCK telLock = SRWLOCK_INIT;
static wchar_t iniPath[1100];
#define CFG_WRLOCK()   AcquireSRWLockExclusive(&cfgLock)
#define CFG_WRUNLOCK() ReleaseSRWLockExclusive(&cfgLock)
#define TEL_WRLOCK()   AcquireSRWLockExclusive(&telLock)
#define TEL_WRUNLOCK() ReleaseSRWLockExclusive(&telLock)
#define TEL_RDLOCK()   AcquireSRWLockShared(&telLock)
#define TEL_RDUNLOCK() ReleaseSRWLockShared(&telLock)
#else
#include <pthread.h>
static pthread_mutex_t cfgLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t telLock = PTHREAD_MUTEX_INITIALIZER;
#define CFG_WRLOCK()   pthread_mutex_lock(&cfgLock)
#define CFG_WRUNLOCK() pthread_mutex_unlock(&cfgLock)
#define TEL_WRLOCK()   pthread_mutex_lock(&telLock)
#define TEL_WRUNLOCK() pthread_mutex_unlock(&telLock)
#define TEL_RDLOCK()   pthread_mutex_lock(&telLock)
#define TEL_RDUNLOCK() pthread_mutex_unlock(&telLock)
#endif

FgSettings fgset = {
    .fg_mode = FG_MODE_ON,
    .native = 0,
    .hudfix = 1,
    .vsync_bypass = 1,
    .auto_min_fps = 28,
    .auto_max_fps = 0,
    .flick_reset = 1,
    .flick_thresh = 180,
    .dlss_fov = 60.0f,
    .hdr_trace = 0,
    .scope_trace = 0,
    .mfg_probe = 0
};

static FgTelemetry gTel = {
    .upscaler = "None",
    .renderW = 0, .renderH = 0, .outW = 0, .outH = 0,
    .baseFps = 0.0f, .presentedFps = 0.0f,
    .slStatus = 0, .fgActive = 0, .autoPausedReason = 0,
    .hudlessActive = 0, .vramMB = 0
};

static int clamp_int(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static char *trim_ws(char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) s[--len] = '\0';
    return s;
}

void config_defaults(FgSettings *s) {
    if (!s) return;
    *s = (FgSettings){
        .fg_mode = FG_MODE_ON,
        .native = 0,
        .hudfix = 1,
        .vsync_bypass = 1,
        .auto_min_fps = 28,
        .auto_max_fps = 0,
        .flick_reset = 1,
        .flick_thresh = 180,
        .dlss_fov = 60.0f,
        .hdr_trace = 0,
        .scope_trace = 0,
        .mfg_probe = 0
    };
}

void config_clamp(FgSettings *s) {
    if (!s) return;
    s->fg_mode = clamp_int(s->fg_mode, FG_MODE_OFF, FG_MODE_AUTO);
    s->native = !!s->native;
    s->hudfix = !!s->hudfix;
    s->vsync_bypass = !!s->vsync_bypass;
    s->auto_min_fps = clamp_int(s->auto_min_fps, 0, 120);
    s->auto_max_fps = clamp_int(s->auto_max_fps, 0, 240);
    s->flick_reset = !!s->flick_reset;
    s->flick_thresh = clamp_int(s->flick_thresh, 20, 2000);
    if (!isfinite(s->dlss_fov)) s->dlss_fov = 60.0f;
    if (s->dlss_fov < 50.0f) s->dlss_fov = 50.0f;
    if (s->dlss_fov > 110.0f) s->dlss_fov = 110.0f;
    s->hdr_trace = !!s->hdr_trace;
    s->scope_trace = !!s->scope_trace;
    s->mfg_probe = !!s->mfg_probe;
}

static int parse_int(const char *val, int *out) {
    if (!val || !*val) return 0;
    char *end = NULL;
    long v = strtol(val, &end, 10);
    if (end == val || *trim_ws(end) != '\0') return 0;
    *out = (int)v;
    return 1;
}

static int parse_float(const char *val, float *out) {
    if (!val || !*val) return 0;
    char *end = NULL;
    float v = strtof(val, &end);
    if (end == val || *trim_ws(end) != '\0' || !isfinite(v)) return 0;
    *out = v;
    return 1;
}

void config_parse_stream(FILE *f, FgSettings *s) {
    if (!f || !s) return;
    config_defaults(s);

    int has_fg_mode = 0;
    int has_legacy_fg = 0;
    int legacy_fg = 1;
    char line[256];

    while (fgets(line, sizeof line, f)) {
        char *p = trim_ws(line);
        if (!*p || *p == '#' || *p == ';') continue;
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        char *k = trim_ws(p);
        char *v = trim_ws(eq + 1);
        int iv = 0;
        float fv = 0.0f;

        if (!strcmp(k, "fg_mode") && parse_int(v, &iv)) {
            s->fg_mode = iv;
            has_fg_mode = 1;
        } else if (!strcmp(k, "framegen") && parse_int(v, &iv)) {
            legacy_fg = !!iv;
            has_legacy_fg = 1;
        } else if (!strcmp(k, "native") && parse_int(v, &iv)) {
            s->native = iv;
        } else if (!strcmp(k, "hudfix") && parse_int(v, &iv)) {
            s->hudfix = iv;
        } else if (!strcmp(k, "vsync_bypass") && parse_int(v, &iv)) {
            s->vsync_bypass = iv;
        } else if (!strcmp(k, "auto_min_fps") && parse_int(v, &iv)) {
            s->auto_min_fps = iv;
        } else if (!strcmp(k, "auto_max_fps") && parse_int(v, &iv)) {
            s->auto_max_fps = iv;
        } else if (!strcmp(k, "flick_reset") && parse_int(v, &iv)) {
            s->flick_reset = iv;
        } else if (!strcmp(k, "flick_thresh") && parse_int(v, &iv)) {
            s->flick_thresh = iv;
        } else if (!strcmp(k, "dlss_fov") && parse_float(v, &fv)) {
            s->dlss_fov = fv;
        } else if (!strcmp(k, "hdr_trace") && parse_int(v, &iv)) {
            s->hdr_trace = iv;
        } else if (!strcmp(k, "scope_trace") && parse_int(v, &iv)) {
            s->scope_trace = iv;
        } else if (!strcmp(k, "mfg_probe") && parse_int(v, &iv)) {
            s->mfg_probe = iv;
        }
    }

    if (!has_fg_mode && has_legacy_fg) {
        s->fg_mode = legacy_fg ? FG_MODE_ON : FG_MODE_OFF;
    }
    config_clamp(s);
}

void config_write_stream(FILE *f, const FgSettings *s) {
    if (!f || !s) return;
    FgSettings c = *s;
    config_clamp(&c);
    fprintf(f,
            "framegen=%d\n"
            "fg_mode=%d\n"
            "native=%d\n"
            "hudfix=%d\n"
            "vsync_bypass=%d\n"
            "auto_min_fps=%d\n"
            "auto_max_fps=%d\n"
            "flick_reset=%d\n"
            "flick_thresh=%d\n"
            "dlss_fov=%.1f\n",
            c.fg_mode != FG_MODE_OFF ? 1 : 0, c.fg_mode, c.native, c.hudfix,
            c.vsync_bypass, c.auto_min_fps, c.auto_max_fps, c.flick_reset,
            c.flick_thresh, c.dlss_fov);
    if (c.hdr_trace) fprintf(f, "hdr_trace=1\n");
    if (c.scope_trace) fprintf(f, "scope_trace=1\n");
    if (c.mfg_probe) fprintf(f, "mfg_probe=1\n");
}

void config_init(const wchar_t *dir) {
#ifdef _WIN32
    if (!dir) return;
    CFG_WRLOCK();
    swprintf(iniPath, sizeof iniPath / sizeof iniPath[0], L"%ls\\framegen.ini", dir);
    CFG_WRUNLOCK();
#else
    (void)dir;
#endif
}

void config_load(void) {
#ifdef _WIN32
    CFG_WRLOCK();
    if (iniPath[0]) {
        FILE *f = _wfopen(iniPath, L"r");
        if (f) {
            FgSettings loaded;
            config_parse_stream(f, &loaded);
            fclose(f);
            fgset = loaded;
        }
    }
    CFG_WRUNLOCK();
#endif
}

void config_save(void) {
#ifdef _WIN32
    CFG_WRLOCK();
    if (iniPath[0]) {
        FILE *f = _wfopen(iniPath, L"w");
        if (f) {
            FgSettings snap = fgset;
            config_write_stream(f, &snap);
            fclose(f);
        }
    }
    CFG_WRUNLOCK();
#endif
}

void config_snapshot(FgSettings *out) {
    if (!out) return;
#ifdef _WIN32
    AcquireSRWLockShared(&cfgLock);
    *out = fgset;
    ReleaseSRWLockShared(&cfgLock);
#else
    CFG_WRLOCK();
    *out = fgset;
    CFG_WRUNLOCK();
#endif
}

void config_apply(const FgSettings *in) {
    if (!in) return;
    FgSettings clamped = *in;
    config_clamp(&clamped);
    CFG_WRLOCK();
    fgset = clamped;
    CFG_WRUNLOCK();
}

void telemetry_update_upscaler(const char *name, uint32_t rw, uint32_t rh,
                               uint32_t ow, uint32_t oh, float baseFps) {
    TEL_WRLOCK();
    if (name) {
        strncpy(gTel.upscaler, name, sizeof gTel.upscaler - 1);
        gTel.upscaler[sizeof gTel.upscaler - 1] = '\0';
    }
    gTel.renderW = rw;
    gTel.renderH = rh;
    gTel.outW = ow;
    gTel.outH = oh;
    gTel.baseFps = baseFps;
    TEL_WRUNLOCK();
}

void telemetry_update_present(float presentedFps, int fgActive, int autoReason,
                              int hudlessActive, uint32_t slStatus, uint64_t vramMB) {
    TEL_WRLOCK();
    gTel.presentedFps = presentedFps;
    gTel.fgActive = fgActive;
    gTel.autoPausedReason = autoReason;
    gTel.hudlessActive = hudlessActive;
    gTel.slStatus = slStatus;
    gTel.vramMB = vramMB;
    TEL_WRUNLOCK();
}

void telemetry_snapshot(FgTelemetry *out) {
    if (!out) return;
    TEL_RDLOCK();
    *out = gTel;
    TEL_RDUNLOCK();
}
