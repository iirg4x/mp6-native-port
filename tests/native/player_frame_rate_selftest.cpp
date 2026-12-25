#include "frame_rate.hpp"
#include "mp6_console.h"
#include "mp6_diag.h"
#include "mp6_perf.h"
#include "mp6_shim_log.h"

#include <cassert>

int main() {
    // Dropped hooks must not even evaluate arguments, including in unoptimized builds.
    int calls = 0;
    mp6_perf_line("tick %d", ++calls);
    mp6_perf_tick(++calls);
    mp6_console_note_proc_slice(++calls, ++calls);
    mp6_draw_census_exec_entry(++calls);
    mp6_load_trace_end(++calls, ++calls, ++calls);
    MP6_LOG_ONCE(++calls, ++calls);
    assert(!mp6_console_is_open() && !mp6_console_captures_input());
    assert(!mp6_perf_on && !mp6_console_stats_active && calls == 0);

    mp6::ui::FrameRate counter;
    uint64_t frames = 5000;
    auto read = [&] { ++calls; return frames; };
    assert(!counter.active());
    assert(!counter.update(0, read));
    // No renderer reads on ordinary frames between displayed values.
    for (uint64_t i = 1; i < 60; ++i) {
        ++frames;
        assert(!counter.update(i * 8'333'333, read));
    }
    assert(calls == 1);
    ++frames;
    assert(counter.update(500'000'000, read) == 120.0);
    assert(calls == 2);
    frames += 45;
    assert(counter.update(1'250'000'000, read) == 60.0);
    counter.reset();
    assert(!counter.active());
    frames += 200;
    assert(!counter.update(1'300'000'000, read));
    assert(!counter.update(6'300'000'000, read)); // suspend
    frames = 1;
    assert(!counter.update(6'800'000'000, read)); // surface recreated
    assert(!counter.update(0, read));             // clock restarted
    frames += 38;
    assert(counter.update(500'000'000, read) == 76.0);
}
