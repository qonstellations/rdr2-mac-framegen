#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "pure_core.h"
#include "config.h"

static void collect_line(const char *line, void *ctx) {
    auto *out = static_cast<std::vector<std::string> *>(ctx);
    out->emplace_back(line);
}

static void test_ring_wraps_and_clamps_long_lines(void) {
    PureRing r;
    pure_ring_init(&r);

    // Force pos near UINT32_MAX - 2 to verify wrap-safe unsigned indexing.
    r.pos = UINT32_MAX - 2u;
    std::string huge(400, 'X');
    for (int i = 0; i < 6; i++) {
        pure_ring_write(&r, 1.5 + i, 42UL, "evt=%d %s", i, huge.c_str());
    }

    std::vector<std::string> lines;
    pure_ring_dump(&r, 4, collect_line, &lines);
    assert(lines.size() == 4);
    assert(lines[0].find("evt=2") != std::string::npos);
    assert(lines[3].find("evt=5") != std::string::npos);
    for (const auto &s : lines) {
        assert(s.size() < PURE_RING_LINE);
    }

    // Requesting more than PURE_RING_SLOTS or pos wraps still caps at capacity.
    r.pos = 10;
    std::vector<std::string> partial;
    pure_ring_dump(&r, 50, collect_line, &partial);
    assert(partial.size() == 10);
}

static void test_logcache_caps_repeats_and_never_hangs_past_128(void) {
    PureLogCache c;
    pure_logcache_init(&c);

    const char *stripped = nullptr;
    uint32_t h1 = pure_logcache_hash("[12:00][streamline][error]file.cpp:42[msg]", &stripped);
    assert(std::strcmp(stripped, "file.cpp:42[msg]") == 0);
    assert(h1 != 0);

    // Same hash: printed 3 times (3rd = FINAL), then suppressed forever.
    assert(pure_logcache_record(&c, h1) == PURE_LOG_PRINT);
    assert(pure_logcache_record(&c, h1) == PURE_LOG_PRINT);
    assert(pure_logcache_record(&c, h1) == PURE_LOG_PRINT_FINAL);
    assert(pure_logcache_record(&c, h1) == PURE_LOG_SUPPRESS);
    assert(pure_logcache_record(&c, h1) == PURE_LOG_SUPPRESS);

    // Fill remaining 127 slots and push 150 more distinct hashes -> must not hang!
    int overflow_once = 0;
    int overflow_suppressed = 0;
    for (uint32_t k = 2; k <= 280; k++) {
        PureLogAction a = pure_logcache_record(&c, k * 2654435761u | 1u);
        if (k <= PURE_LOGCACHE_SLOTS) {
            assert(a == PURE_LOG_PRINT);
        } else if (a == PURE_LOG_OVERFLOW_ONCE) {
            overflow_once++;
        } else {
            assert(a == PURE_LOG_SUPPRESS);
            overflow_suppressed++;
        }
    }
    assert(overflow_once == 1);
    assert(overflow_suppressed == 280 - (int)PURE_LOGCACHE_SLOTS - 1);
    assert(c.overflow_count > 0);
}

static void test_logcache_concurrent_threads_and_zero_hash(void) {
    PureLogCache c;
    pure_logcache_init(&c);
    std::mutex lk;

    // Hash 0 must still occupy cleanly without masquerading as an empty slot.
    assert(pure_logcache_record(&c, 0u) == PURE_LOG_PRINT);
    assert(pure_logcache_record(&c, 0u) == PURE_LOG_PRINT);
    assert(pure_logcache_record(&c, 0u) == PURE_LOG_PRINT_FINAL);
    assert(pure_logcache_record(&c, 0u) == PURE_LOG_SUPPRESS);

    std::vector<std::thread> workers;
    for (int t = 0; t < 4; t++) {
        workers.emplace_back([&, t]() {
            for (int i = 0; i < 80; i++) {
                std::string msg = "[0][sl][err]mod_" + std::to_string(t) + ".cpp:" + std::to_string(i) + "[x]";
                uint32_t h = pure_logcache_hash(msg.c_str(), nullptr);
                std::lock_guard<std::mutex> g(lk);
                (void)pure_logcache_record(&c, h);
            }
        });
    }
    for (auto &w : workers) w.join();
    assert(c.overflow_logged == 1);
}

static void test_rtv_table_zero_collisions_and_eviction(void) {
    auto t = std::make_unique<PureRtvTable>();
    pure_rtv_init(t.get());

    // Zero handle must be rejected cleanly.
    assert(pure_rtv_put(t.get(), 0u, (void *)0x1234) == 0);
    assert(pure_rtv_get(t.get(), 0u) == nullptr);

    // Fill all 65,536 slots with unique handles (first entry h=8 has lowest seq=1).
    for (uint32_t k = 1; k <= PURE_RTV_SLOTS; k++) {
        uintptr_t h = (uintptr_t)k * 8u;
        void *r = (void *)(uintptr_t)(0x100000u + k);
        assert(pure_rtv_put(t.get(), h, r) == 1);
    }
    assert(t->count == PURE_RTV_SLOTS);
    assert(pure_rtv_get(t.get(), 8u) == (void *)0x100001u);

    // Updating an existing handle keeps count at capacity and updates seq/resource.
    assert(pure_rtv_put(t.get(), 8u, (void *)0xDEAD0001u) == 1);
    assert(t->count == PURE_RTV_SLOTS);
    assert(pure_rtv_get(t.get(), 8u) == (void *)0xDEAD0001u);

    // Inserting a brand-new handle evicts oldest seq (which is now k=2, h=16) without breaking neighbors.
    uintptr_t extra_h = ((uintptr_t)PURE_RTV_SLOTS + 1u) * 8u;
    void *extra_r = (void *)0xBEEF0001u;
    assert(pure_rtv_put(t.get(), extra_h, extra_r) == 1);
    assert(t->count == PURE_RTV_SLOTS);
    assert(pure_rtv_get(t.get(), extra_h) == extra_r);
    assert(pure_rtv_get(t.get(), 16u) == nullptr);
    assert(pure_rtv_get(t.get(), 8u) == (void *)0xDEAD0001u);
    assert(pure_rtv_get(t.get(), 24u) == (void *)0x100003u);
}

static void test_fifo_ordering_hudless_pairing_and_drain(void) {
    PureFrameFifo f;
    pure_fifo_init(&f);
    PureFrameEntry out{}, ev{};

    assert(pure_fifo_pop(&f, &out) == 0);

    // Pipelined evaluations N=1 and N=2 before Present(1).
    PureFrameEntry e1{ 1u, (void *)0xA1, (void *)0xC1, nullptr, 100u, 1.2 };
    PureFrameEntry e2{ 2u, (void *)0xA2, (void *)0xC2, nullptr, 200u, 1.4 };
    assert(pure_fifo_push(&f, &e1, &ev) == 0);
    assert(pure_fifo_push(&f, &e2, &ev) == 0);

    // Attach HUD-less textures out of order -> must pair by frame_id.
    assert(pure_fifo_attach_hudless(&f, 2u, (void *)0xB2) == 1);
    assert(pure_fifo_attach_hudless(&f, 1u, (void *)0xB1) == 1);
    assert(pure_fifo_attach_hudless(&f, 99u, (void *)0xB9) == 0);

    assert(pure_fifo_pop(&f, &out) == 1);
    assert(out.frame_id == 1u && out.token == (void *)0xA1 && out.hudless_tex == (void *)0xB1);

    // Overflow drops oldest and reports evicted entry.
    for (uint32_t k = 3; k <= 6; k++) {
        PureFrameEntry ek{ k, (void *)(uintptr_t)(0xA0 + k), nullptr, nullptr, k * 100u, 0.0 };
        int evicted = pure_fifo_push(&f, &ek, &ev);
        if (k == 6) {
            assert(evicted == 1);
            assert(ev.frame_id == 2u);
        } else {
            assert(evicted == 0);
        }
    }
    assert(f.count == PURE_FIFO_CAP);
    pure_fifo_drain(&f);
    assert(f.count == 0);
    assert(pure_fifo_pop(&f, &out) == 0);
}

static void test_config_ini_parsing_clamping_and_telemetry(void) {
    FgSettings s;
    config_defaults(&s);
    assert(s.fg_mode == FG_MODE_ON);
    assert(s.hudfix == 1 && s.vsync_bypass == 1);
    assert(std::fabs(s.dlss_fov - 60.0f) < 1e-5f);

    // Legacy v0.3 INI with comments, float FOV, out-of-range values, and malformed line.
    const char *ini_text =
        "# comment line\n"
        "; semicolon comment\n"
        "framegen=0\n"
        "native = 1\n"
        "dlss_fov = 75.5\n"
        "auto_min_fps=999\n"
        "auto_max_fps=-5\n"
        "flick_thresh=5\n"
        "bad_float=notanumber\n"
        "hudfix=0\n";
    FILE *mf = std::tmpfile();
    assert(mf != nullptr);
    std::fputs(ini_text, mf);
    std::rewind(mf);
    config_parse_stream(mf, &s);
    std::fclose(mf);

    assert(s.fg_mode == FG_MODE_OFF);
    assert(s.native == 1);
    assert(std::fabs(s.dlss_fov - 75.5f) < 1e-4f);
    assert(s.auto_min_fps == 120);
    assert(s.auto_max_fps == 0);
    assert(s.flick_thresh == 20);
    assert(s.hudfix == 0);

    // Explicit fg_mode=2 must take precedence over legacy framegen=0 regardless of order.
    const char *ini_auto = "fg_mode=2\nframegen=0\ndlss_fov=999.0\n";
    FILE *mf2 = std::tmpfile();
    assert(mf2 != nullptr);
    std::fputs(ini_auto, mf2);
    std::rewind(mf2);
    config_parse_stream(mf2, &s);
    std::fclose(mf2);
    assert(s.fg_mode == FG_MODE_AUTO);
    assert(std::fabs(s.dlss_fov - 110.0f) < 1e-4f);

    // Round-trip write & re-parse.
    s.native = 1;
    s.hudfix = 0;
    FILE *mf3 = std::tmpfile();
    assert(mf3 != nullptr);
    config_write_stream(mf3, &s);
    std::rewind(mf3);
    FgSettings s2;
    config_parse_stream(mf3, &s2);
    std::fclose(mf3);
    assert(s2.fg_mode == FG_MODE_AUTO && s2.native == 1 && s2.hudfix == 0);
    assert(std::fabs(s2.dlss_fov - 110.0f) < 1e-4f);

    // Thread-safe telemetry snapshot.
    telemetry_update_upscaler("FSR2", 1280, 720, 1920, 1080, 48.5f);
    telemetry_update_present(96.0f, 1, 0, 1, 0u, 128ull);
    FgTelemetry t{};
    telemetry_snapshot(&t);
    assert(std::strcmp(t.upscaler, "FSR2") == 0);
    assert(t.renderW == 1280 && t.outW == 1920);
    assert(t.fgActive == 1 && t.hudlessActive == 1 && t.vramMB == 128ull);
}

int main(void) {
    test_ring_wraps_and_clamps_long_lines();
    test_logcache_caps_repeats_and_never_hangs_past_128();
    test_logcache_concurrent_threads_and_zero_hash();
    test_rtv_table_zero_collisions_and_eviction();
    test_fifo_ordering_hudless_pairing_and_drain();
    test_config_ini_parsing_clamping_and_telemetry();
    std::printf("test_stability: ALL PASSED\n");
    return 0;
}
