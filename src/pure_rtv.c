#include "pure_core.h"
#include <limits.h>
#include <string.h>

static uint32_t rtv_slot(uintptr_t h) {
    return (uint32_t)(((h >> 3) * 2654435761u) % PURE_RTV_SLOTS);
}

void pure_rtv_init(PureRtvTable *t) {
    if (!t) return;
    memset(t, 0, sizeof *t);
}

int pure_rtv_put(PureRtvTable *t, uintptr_t h, void *r) {
    if (!t || h == 0u) return 0;

    uint32_t i = rtv_slot(h);
    uint64_t min_seq = UINT64_MAX;
    uint32_t min_idx = i;

    for (uint32_t n = 0; n < PURE_RTV_SLOTS; n++) {
        PureRtvEntry *e = &t->entries[i];
        if (e->h == 0u) {
            *e = (PureRtvEntry){ h, r, ++t->seq };
            t->count++;
            return 1;
        }
        if (e->h == h) {
            e->r = r;
            e->seq = ++t->seq;
            return 1;
        }
        if (e->seq < min_seq) {
            min_seq = e->seq;
            min_idx = i;
        }
        i = (i + 1u) % PURE_RTV_SLOTS;
    }

    // Table saturated: evict oldest entry in place without clearing h to 0
    // so downstream open-addressed probe chains remain intact.
    t->entries[min_idx] = (PureRtvEntry){ h, r, ++t->seq };
    return 1;
}

void *pure_rtv_get(const PureRtvTable *t, uintptr_t h) {
    if (!t || h == 0u) return NULL;
    uint32_t i = rtv_slot(h);
    for (uint32_t n = 0; n < PURE_RTV_SLOTS && t->entries[i].h; n++) {
        if (t->entries[i].h == h) return t->entries[i].r;
        i = (i + 1u) % PURE_RTV_SLOTS;
    }
    return NULL;
}
