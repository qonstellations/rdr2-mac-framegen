#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "log.h"
#include "pure_core.h"

static FILE *logf;
static HANDLE logHandle = INVALID_HANDLE_VALUE;
static CRITICAL_SECTION lk;
static LARGE_INTEGER logQpf, logStart;
static PureRing gRing;
static const char *volatile gStage = "startup";
static volatile LONG crashLogs;

static double log_elapsed_sec(void) {
    if (!logQpf.QuadPart) return GetTickCount64() / 1000.0;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (double)(now.QuadPart - logStart.QuadPart) / (double)logQpf.QuadPart;
}

void log_init(const wchar_t *logPath) {
    InitializeCriticalSection(&lk);
    QueryPerformanceFrequency(&logQpf);
    QueryPerformanceCounter(&logStart);
    pure_ring_init(&gRing);
    if (!logPath) return;
    logf = _wfopen(logPath, L"w");
    if (logf) logHandle = (HANDLE)_get_osfhandle(_fileno(logf));
}

void L(const char *fmt, ...) {
    if (!logf) return;
    EnterCriticalSection(&lk);
    fprintf(logf, "[%8.3f] ", GetTickCount64() / 1000.0);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(logf, fmt, ap);
    va_end(ap);
    fputc('\n', logf);
    fflush(logf);
    LeaveCriticalSection(&lk);
}

void slog(const char *s) {
    if (s) L("%s", s);
}

void R(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    pure_ring_vwrite(&gRing, log_elapsed_sec(), (unsigned long)GetCurrentThreadId(), fmt, ap);
    va_end(ap);
}

void log_set_stage(const char *s) {
    gStage = s ? s : "unknown";
}

const char *log_stage(void) {
    return gStage;
}

// ---- Lock-free / minimal-stack VEH formatting (safe on stack overflow) ----
typedef struct {
    char buf[512];
    size_t len;
} VehBuf;

static void veh_flush(VehBuf *vb) {
    if (logHandle != INVALID_HANDLE_VALUE && vb->len > 0) {
        DWORD written = 0;
        WriteFile(logHandle, vb->buf, (DWORD)vb->len, &written, NULL);
    }
    vb->len = 0;
}

static void veh_putc(VehBuf *vb, char ch) {
    if (vb->len + 1 >= sizeof vb->buf) veh_flush(vb);
    vb->buf[vb->len++] = ch;
}

static void veh_puts(VehBuf *vb, const char *s) {
    if (!s) s = "(null)";
    while (*s) veh_putc(vb, *s++);
}

static void veh_hex(VehBuf *vb, uint64_t v) {
    static const char hex[] = "0123456789abcdef";
    char tmp[16];
    int n = 0;
    if (v == 0) { veh_putc(vb, '0'); return; }
    while (v && n < 16) { tmp[n++] = hex[v & 0xFu]; v >>= 4; }
    while (n > 0) veh_putc(vb, tmp[--n]);
}

static void veh_dec(VehBuf *vb, uint64_t v) {
    char tmp[20];
    int n = 0;
    if (v == 0) { veh_putc(vb, '0'); return; }
    while (v && n < 20) { tmp[n++] = (char)('0' + (v % 10u)); v /= 10u; }
    while (n > 0) veh_putc(vb, tmp[--n]);
}

static const char *where_addr(ULONG_PTR a, char *buf, size_t n, ULONG_PTR *off_out) {
    HMODULE m = NULL;
    char name[MAX_PATH];
    if (a < 0x10000 || !GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                           (LPCSTR)a, &m))
        return NULL;
    DWORD len = GetModuleFileNameA(m, name, MAX_PATH);
    if (!len || len >= MAX_PATH) return NULL;
    const char *b = strrchr(name, '\\');
    b = b ? b + 1 : name;
    size_t blen = strlen(b);
    if (blen >= n) blen = n - 1;
    memcpy(buf, b, blen);
    buf[blen] = '\0';
    if (off_out) *off_out = a - (ULONG_PTR)m;
    return buf;
}

static void veh_where(VehBuf *vb, ULONG_PTR a) {
    char name[MAX_PATH];
    ULONG_PTR off = 0;
    if (where_addr(a, name, sizeof name, &off)) {
        veh_puts(vb, name);
        veh_puts(vb, "+0x");
        veh_hex(vb, (uint64_t)off);
    } else {
        veh_puts(vb, "not in any module");
    }
}

static void veh_ring_cb(const char *line, void *ctx) {
    VehBuf *vb = (VehBuf *)ctx;
    veh_puts(vb, "  ");
    veh_puts(vb, line);
    veh_putc(vb, '\n');
}

static LONG CALLBACK on_exception(EXCEPTION_POINTERS *e) {
    DWORD code = e->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_STACK_OVERFLOW)
        return EXCEPTION_CONTINUE_SEARCH;

    LONG k = InterlockedIncrement(&crashLogs);
    if (k > 10 || logHandle == INVALID_HANDLE_VALUE) return EXCEPTION_CONTINUE_SEARCH;

    VehBuf vb;
    vb.len = 0;
    CONTEXT *c = e->ContextRecord;
    DWORD nparams = e->ExceptionRecord->NumberParameters;
    ULONG_PTR *info = e->ExceptionRecord->ExceptionInformation;

    veh_puts(&vb, "\nEXCEPTION #"); veh_dec(&vb, (uint64_t)k);
    veh_puts(&vb, " 0x"); veh_hex(&vb, code);
    veh_puts(&vb, " at 0x"); veh_hex(&vb, (uint64_t)(uintptr_t)e->ExceptionRecord->ExceptionAddress);
    veh_puts(&vb, " ("); veh_where(&vb, (ULONG_PTR)e->ExceptionRecord->ExceptionAddress); veh_puts(&vb, ")");
    if (code == EXCEPTION_ACCESS_VIOLATION && nparams >= 2) {
        veh_puts(&vb, info[0] == 8 ? " executing 0x" : info[0] ? " writing 0x" : " reading 0x");
        veh_hex(&vb, (uint64_t)info[1]);
    }
    veh_puts(&vb, " | stage="); veh_puts(&vb, gStage);
    veh_puts(&vb, " thread="); veh_dec(&vb, GetCurrentThreadId());
    veh_putc(&vb, '\n');

    veh_puts(&vb, "  rip="); veh_hex(&vb, c->Rip);
    veh_puts(&vb, " rsp="); veh_hex(&vb, c->Rsp);
    veh_puts(&vb, " rbp="); veh_hex(&vb, c->Rbp);
    veh_puts(&vb, " rax="); veh_hex(&vb, c->Rax);
    veh_puts(&vb, " rbx="); veh_hex(&vb, c->Rbx);
    veh_puts(&vb, " rcx="); veh_hex(&vb, c->Rcx);
    veh_puts(&vb, " rdx="); veh_hex(&vb, c->Rdx);
    veh_puts(&vb, " r8=");  veh_hex(&vb, c->R8);
    veh_puts(&vb, " r9=");  veh_hex(&vb, c->R9);
    veh_putc(&vb, '\n');

    ULONG_PTR lo = 0, hi = 0;
    GetCurrentThreadStackLimits(&lo, &hi);
    if (c->Rsp >= lo && c->Rsp + 8 <= hi) {
        ULONG_PTR ret = *(ULONG_PTR *)c->Rsp;
        veh_puts(&vb, "  [rsp] = 0x"); veh_hex(&vb, (uint64_t)ret);
        veh_puts(&vb, " ("); veh_where(&vb, ret); veh_puts(&vb, ") <- likely caller\n");
        int found = 0;
        for (ULONG_PTR p = c->Rsp; p + 8 <= hi && p < c->Rsp + 16384 && found < 40; p += 8) {
            ULONG_PTR v = *(ULONG_PTR *)p;
            char tmp[MAX_PATH];
            ULONG_PTR off = 0;
            if (where_addr(v, tmp, sizeof tmp, &off)) {
                veh_puts(&vb, "  stack +0x"); veh_hex(&vb, (uint64_t)(p - c->Rsp));
                veh_puts(&vb, ": "); veh_puts(&vb, tmp);
                veh_puts(&vb, "+0x"); veh_hex(&vb, (uint64_t)off);
                veh_putc(&vb, '\n');
                found++;
            }
        }
    } else {
        veh_puts(&vb, "  stack pointer outside thread stack (0x");
        veh_hex(&vb, (uint64_t)lo); veh_puts(&vb, "..0x"); veh_hex(&vb, (uint64_t)hi);
        veh_puts(&vb, ")\n");
    }

    if (k <= 3) {
        veh_puts(&vb, "--- black box:\n");
        pure_ring_dump(&gRing, k == 1 ? PURE_RING_SLOTS : 60u, veh_ring_cb, &vb);
        veh_puts(&vb, "--- end of black box\n");
    }
    veh_flush(&vb);
    return EXCEPTION_CONTINUE_SEARCH;
}

void log_install_veh(void) {
    AddVectoredExceptionHandler(1, on_exception);
}
