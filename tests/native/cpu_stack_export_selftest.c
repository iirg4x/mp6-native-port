/* Use the real sampler and writer, with direct access to inject a wrapped
 * buffer and symbol names without waiting for 524,288 live samples. */
#include "../../src/host/host_win32.c"

long mp6_tick_count;
static volatile unsigned cpu_result;

__attribute__((noinline)) static void cpu_stack_leaf(void)
{
    for (unsigned i = 0; i < 400000; i++) cpu_result += i & 15u;
}

__attribute__((noinline)) static void cpu_stack_parent(void)
{
    uint64_t until = mp6_host_monotonic_ns() + 500000000;
    while (mp6_host_monotonic_ns() < until) cpu_stack_leaf();
}

static void count_samples(void *user, long count, long total, const char *name)
{
    (void)name;
    long *result = user;
    *result = count == total ? total : -1;
}

static int fail(const char *message)
{
    fprintf(stderr, "%s\n", message);
    return 1;
}

int main(void)
{
    const uint64_t gamePc = 0x701f30, renderPc = 0x12345678;
    uint64_t start;
    LONG end, stopped;

    mp6_host_init();
    if (g_samples || mp6_host_sample_export("inactive.json", 0, UINT64_MAX)) return fail("inactive sampler");
    start = mp6_host_monotonic_ns();
    if (!mp6_host_sample_begin(1)) return fail("start sampler");
    cpu_stack_parent();
    mp6_host_sample_pause(1);
    stopped = g_sampleCount;
    if (!mp6_host_sample_export("live.json", start, mp6_host_monotonic_ns())) return fail("live export");
    if (g_sampleCount != stopped) return fail("paused sampler added a stack");
    if (mp6_host_sample_export("live.json", start, mp6_host_monotonic_ns())) return fail("overwrote profile");
    if (mp6_host_sample_export("empty.json", UINT64_MAX, UINT64_MAX)) return fail("empty export");

    /* A stride of two must keep both interleaved threads' function counts. */
    g_sampleCount = 100000;
    g_sampleFnCount = 2;
    strcpy(g_sampleFns[0].name, "game");
    strcpy(g_sampleFns[1].name, "render");
    for (LONG i = 0; i < g_sampleCount; i++) {
        g_samples[i].ns = (uint64_t)i;
        g_samples[i].thread = (short)(i % 2);
        g_samples[i].fn = (short)(i % 2 + 1);
    }
    for (int thread = 0; thread < 2; thread++) {
        long total = 0;
        mp6_sample_top(0, 99999, 1, thread, 1, count_samples, &total);
        if (total != 25000) return fail("interleaved threads thinned unevenly");
    }

    /* Force the oldest twelve slots out of the ring, then export the first
     * two retained samples with caller and leaf frames. */
    memset(g_samples, 0, MP6_SAMPLE_MAX * sizeof(*g_samples));
    g_sampleCount = MP6_SAMPLE_MAX + 12;
    for (LONG i = 12; i < g_sampleCount; i++) {
        Mp6Sample *sample = &g_samples[i % MP6_SAMPLE_MAX];
        sample->ns = (uint64_t)i;
        sample->thread = (short)(i % 2);
    }
    g_samples[12].pc[0] = gamePc;
    g_samples[12].pc[1] = renderPc;
    g_samples[13].pc[0] = renderPc - 1;
    Mp6SamplePc *game = mp6_sample_pc_slot(gamePc);
    Mp6SamplePc *render = mp6_sample_pc_slot(renderPc - 1);
    if (!game || !render || game == render) return fail("symbol cache fixture");
    game->pc = gamePc;
    strcpy(game->name, "leaf\n\"quote\"\\backslash\t");
    render->pc = renderPc - 1;
    strcpy(render->name, "caller");
    if (mp6_sample_lower(0, 1, &end) != 12 || end != g_sampleCount) return fail("wrapped ring bounds");
    if (!mp6_host_sample_export("wrapped.json", 0, 13)) return fail("wrapped export");
    return 0;
}
