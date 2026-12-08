// log.h: thread-safe ngxlog.txt logger, crash black-box ring, and lock-free VEH.
#pragma once
#include <stddef.h>
#include <wchar.h>

#ifdef __cplusplus
extern "C" {
#endif

void log_init(const wchar_t *logPath);
void L(const char *fmt, ...);
void slog(const char *s);
void R(const char *fmt, ...);
void log_set_stage(const char *s);
const char *log_stage(void);
void log_install_veh(void);

#ifdef __cplusplus
}
#endif
