#include "pure_core.h"
#include <string.h>

void pure_logcache_init(PureLogCache *c) {
    if (!c) return;
    memset(c, 0, sizeof *c);
}

uint32_t pure_logcache_hash(const char *msg, const char **stripped_out) {
    if (!msg) {
        if (stripped_out) *stripped_out = "";
        return 1u;
    }
    const char *p = msg;
    while (*p == '[') {
        const char *e = strchr(p, ']');
        if (!e) break;
        p = e + 1;
    }
    if (stripped_out) *stripped_out = p;

    uint32_t h = 2166136261u;
    for (const char *q = p; *q && *q != '['; q++) {
        h = (h ^ (unsigned char)*q) * 16777619u;
    }
    return h ? h : 1u;  // 0 marks an empty slot in seen[]
}

PureLogAction pure_logcache_record(PureLogCache *c, uint32_t hash) {
    if (!c) return PURE_LOG_SUPPRESS;
    if (hash == 0u) hash = 1u;

    uint32_t i = hash % PURE_LOGCACHE_SLOTS;
    for (uint32_t n = 0; n < PURE_LOGCACHE_SLOTS; n++) {
        if (c->seen[i] == 0u) {
            c->seen[i] = hash;
            c->count[i] = 1u;
            return PURE_LOG_PRINT;
        }
        if (c->seen[i] == hash) {
            uint32_t cnt = ++c->count[i];
            if (cnt == 3u) return PURE_LOG_PRINT_FINAL;
            if (cnt < 3u) return PURE_LOG_PRINT;
            return PURE_LOG_SUPPRESS;
        }
        i = (i + 1u) % PURE_LOGCACHE_SLOTS;
    }

    c->overflow_count++;
    if (!c->overflow_logged) {
        c->overflow_logged = 1;
        return PURE_LOG_OVERFLOW_ONCE;
    }
    return PURE_LOG_SUPPRESS;
}
