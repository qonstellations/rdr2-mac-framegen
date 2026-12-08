#include "pure_core.h"
#include <string.h>

void pure_fifo_init(PureFrameFifo *f) {
    if (!f) return;
    memset(f, 0, sizeof *f);
}

int pure_fifo_push(PureFrameFifo *f, const PureFrameEntry *entry, PureFrameEntry *evicted_out) {
    if (!f || !entry) return 0;
    int evicted = 0;
    if (f->count == PURE_FIFO_CAP) {
        if (evicted_out) *evicted_out = f->items[f->head];
        f->head = (f->head + 1u) % PURE_FIFO_CAP;
        f->count--;
        evicted = 1;
    }
    uint32_t slot = (f->head + f->count) % PURE_FIFO_CAP;
    f->items[slot] = *entry;
    f->count++;
    return evicted;
}

int pure_fifo_pop(PureFrameFifo *f, PureFrameEntry *out) {
    if (!f || f->count == 0u) return 0;
    if (out) *out = f->items[f->head];
    f->head = (f->head + 1u) % PURE_FIFO_CAP;
    f->count--;
    return 1;
}

int pure_fifo_attach_hudless(PureFrameFifo *f, uint32_t frame_id, void *hudless_tex) {
    if (!f) return 0;
    for (uint32_t n = 0; n < f->count; n++) {
        uint32_t slot = (f->head + n) % PURE_FIFO_CAP;
        if (f->items[slot].frame_id == frame_id) {
            f->items[slot].hudless_tex = hudless_tex;
            return 1;
        }
    }
    return 0;
}

void pure_fifo_drain(PureFrameFifo *f) {
    if (!f) return;
    memset(f, 0, sizeof *f);
}
