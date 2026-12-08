// pure_core.h: zero-Win32 pure C production helpers shared by version.dll and host tests.
#pragma once
#include <stdarg.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- Circular crash black-box ring buffer ---------------------------------
#define PURE_RING_SLOTS 512u
#define PURE_RING_LINE  200u

typedef struct {
    char lines[PURE_RING_SLOTS][PURE_RING_LINE];
    volatile uint64_t pos;
} PureRing;

void pure_ring_init(PureRing *r);
void pure_ring_vwrite(PureRing *r, double sec, unsigned long tid, const char *fmt, va_list ap);
void pure_ring_write(PureRing *r, double sec, unsigned long tid, const char *fmt, ...);
void pure_ring_dump(const PureRing *r, uint32_t max_last,
                    void (*cb)(const char *line, void *ctx), void *ctx);

// ---- Bounded Streamline log deduplication cache ---------------------------
#define PURE_LOGCACHE_SLOTS 128u

typedef enum {
    PURE_LOG_SUPPRESS = 0,
    PURE_LOG_PRINT = 1,
    PURE_LOG_PRINT_FINAL = 2,
    PURE_LOG_OVERFLOW_ONCE = 3
} PureLogAction;

typedef struct {
    uint32_t seen[PURE_LOGCACHE_SLOTS];
    uint32_t count[PURE_LOGCACHE_SLOTS];
    uint32_t overflow_count;
    int overflow_logged;
} PureLogCache;

void pure_logcache_init(PureLogCache *c);
uint32_t pure_logcache_hash(const char *msg, const char **stripped_out);
PureLogAction pure_logcache_record(PureLogCache *c, uint32_t hash);

// ---- Sequence-evicting RTV -> resource lookup table ----------------------
#define PURE_RTV_SLOTS 65536u

typedef struct {
    uintptr_t h;
    void *r;
    uint64_t seq;
} PureRtvEntry;

typedef struct {
    PureRtvEntry entries[PURE_RTV_SLOTS];
    uint64_t seq;
    uint32_t count;
} PureRtvTable;

void pure_rtv_init(PureRtvTable *t);
int  pure_rtv_put(PureRtvTable *t, uintptr_t h, void *r);
void *pure_rtv_get(const PureRtvTable *t, uintptr_t h);

// ---- Bounded frame-token & HUD-less pairing FIFO -------------------------
#define PURE_FIFO_CAP 4u

typedef struct {
    uint32_t frame_id;
    void *token;
    void *cmdlist;
    void *hudless_tex;
    uint64_t eval_qpc;
    double sleep_ms;
} PureFrameEntry;

typedef struct {
    PureFrameEntry items[PURE_FIFO_CAP];
    uint32_t head;
    uint32_t count;
} PureFrameFifo;

void pure_fifo_init(PureFrameFifo *f);
int  pure_fifo_push(PureFrameFifo *f, const PureFrameEntry *entry, PureFrameEntry *evicted_out);
int  pure_fifo_pop(PureFrameFifo *f, PureFrameEntry *out);
int  pure_fifo_attach_hudless(PureFrameFifo *f, uint32_t frame_id, void *hudless_tex);
void pure_fifo_drain(PureFrameFifo *f);

#ifdef __cplusplus
}
#endif
