#include "pure_core.h"
#include <stdio.h>
#include <string.h>

void pure_ring_init(PureRing *r) {
    if (!r) return;
    memset(r, 0, sizeof *r);
}

void pure_ring_vwrite(PureRing *r, double sec, unsigned long tid, const char *fmt, va_list ap) {
    if (!r || !fmt) return;
    uint64_t idx = __atomic_fetch_add(&r->pos, 1ull, __ATOMIC_RELAXED);
    char *dst = r->lines[idx & (PURE_RING_SLOTS - 1u)];
    int n = snprintf(dst, PURE_RING_LINE, "[%8.3f t%lu] ", sec, tid);
    if (n < 0) n = 0;
    if ((size_t)n >= PURE_RING_LINE) {
        dst[PURE_RING_LINE - 1u] = '\0';
        return;
    }
    vsnprintf(dst + n, PURE_RING_LINE - (size_t)n, fmt, ap);
    dst[PURE_RING_LINE - 1u] = '\0';
}

void pure_ring_write(PureRing *r, double sec, unsigned long tid, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    pure_ring_vwrite(r, sec, tid, fmt, ap);
    va_end(ap);
}

void pure_ring_dump(const PureRing *r, uint32_t max_last,
                    void (*cb)(const char *line, void *ctx), void *ctx) {
    if (!r || !cb || max_last == 0) return;
    uint64_t end = __atomic_load_n(&r->pos, __ATOMIC_ACQUIRE);
    uint64_t avail = end < PURE_RING_SLOTS ? end : PURE_RING_SLOTS;
    uint64_t want = max_last < avail ? (uint64_t)max_last : avail;
    uint64_t start = end - want;
    for (uint64_t i = start; i < end; i++) {
        cb(r->lines[i & (PURE_RING_SLOTS - 1u)], ctx);
    }
}
