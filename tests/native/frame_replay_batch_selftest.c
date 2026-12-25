#include <assert.h>
#include <time.h>
#include "replay-under-test.inc"

/* Aurora material records (frame interpolation's scanner asks for z/blend mode). */
int GX2MaterialDepthRegs(u32 handle, u32 out[4]) { (void)handle; (void)out; abort(); }
void GX2SetWaterReplayPhase(float ticks) { assert(isfinite(ticks)); }

#ifdef _WIN32
/* Reverse scheduling also exercises disjoint writes in the ray-scene fixture. */
static int parallel_jobs;
void mp6_parallel_for(int count, Mp6ParallelJob job, void *context)
{
    parallel_jobs = count;
    for (int i = count; i-- > 0;) job(i, context);
}

void mp6_parallel_for_while(int count, Mp6ParallelJob job, void *context,
                            void (*local)(void *), void *local_context)
{
    if (local) local(local_context);
    mp6_parallel_for(count, job, context);
}
#endif

long mp6_tick_count;
static int camera_cut, model_resets;
static const float (*camera_current_view)[4], (*camera_previous_view)[4];
int mp6_console_cvar_get(int id, int value) { (void)id; return value; }
int mp6_fi_model_camera_stable(int camera) { return camera != 1 && !camera_cut; }
int mp6_fi_model_skinned_turn(int model, uint32_t generation, unsigned object)
{
    (void)model; (void)generation; (void)object;
    return 0;
}
int mp6_fi_model_camera_views(int camera, float cur[3][4], float prev[3][4])
{
    if (!camera_current_view || !camera_previous_view || !mp6_fi_model_camera_stable(camera)) return 0;
    memcpy(cur, camera_current_view, sizeof(float[3][4]));
    memcpy(prev, camera_previous_view, sizeof(float[3][4]));
    return 1;
}

/* These engine seams are retained by the Windows linker, but must never be
 * reached by the isolated replay builder. Fail the test if that changes. */
int mp6_enh_unlocked_fps(void) { abort(); }
#ifndef MP6_FI_PRESENT_WINDOW_TEST
int mp6_launcher_cfg_smooth_frames(void) { abort(); }
#endif
int mp6_tick_interpolation_possible(void) { abort(); }
int mp6_fi_capture_camera_id(void) { abort(); }
int mp6_fi_capture_context_next(int *camera, int *model, uint32_t *generation,
                              uint16_t *sub, uint16_t *ordinal) { abort(); }
#ifndef MP6_FI_PRESENT_WINDOW_TEST
void mp6_ao_begin_frame(void) { abort(); }
#endif
void aurora_gx_set_drain_capture(void (*fn)(const void *, uint32_t, void *), void *user) { abort(); }
uint32_t aurora_gx_pending(const uint8_t **data) { abort(); }
void aurora_gx_export_write_state(uint32_t *bp, uint32_t *z, uint32_t *color) { abort(); }
void aurora_gx_export_vtx_layout(uint8_t *desc, uint8_t *cnt, uint8_t *type) { abort(); }
int mp6_fi_model_cull_camera_views(int camera, float current[3][4], float previous[3][4])
{
    return mp6_fi_model_camera_views(camera, current, previous);
}
void mp6_fi_model_reset(void) { ++model_resets; }
#ifdef MP6_FI_DEMAND_WINDOW_TEST
#ifdef _WIN32
void mp6_rt_scene_retain(const Mp6RtSceneSnapshot *scene) { (void)scene; abort(); }
#endif
static int test_sealing;
static const uint64_t *test_clock;
static size_t test_clock_left;
#ifdef MP6_FI_PRESENT_WINDOW_TEST
static int test_present_clock_active;
static uint64_t test_present_now;
#endif

void mp6_fi_model_snapshot(void) { assert(test_sealing); }
void mp6_fi_model_animlog(long tick) { (void)tick; assert(test_sealing); }
int mp6_fi_deformed_list(const Mp6FiDeformed **out)
{
    assert(test_sealing);
    *out = NULL;
    return 0;
}
uint64_t mp6_host_monotonic_ns(void)
{
#ifdef MP6_FI_PRESENT_WINDOW_TEST
    if (test_present_clock_active && !test_clock_left) return test_present_now;
#endif
    assert(test_clock_left);
    --test_clock_left;
    return *test_clock++;
}

static void set_test_clock(const uint64_t *values, size_t count)
{
    assert(test_clock_left == 0);
    test_clock = values;
    test_clock_left = count;
}
#else
void mp6_fi_model_snapshot(void) { abort(); }
void mp6_fi_model_animlog(long tick) { (void)tick; abort(); }
uint64_t mp6_host_monotonic_ns(void) { abort(); }
#endif

/* Frozen pre-batched stream walker.  Keep this oracle intentionally boring:
 * it is the old one-command-at-a-time loop copied before the NOP-span change.
 * The test below compares the candidate's commands, position fingerprint,
 * validity and chunk-boundary census against this implementation. */
static void fi_walk_stream_reference(FiStream *s)
{
    FiVtxState vs;
    uint32_t pos = 0, chunkIdx = 0, aoIdx = 0;
    fi_pair_cache_invalidate();
    s->walked = 1;
    s->walkOk = 0;
    s->posCount = 0;
    s->commandCount = 0;
    if (s->aoCount > FI_AO_MAX) return;
    fi_seed_state(&vs, s);
    while (pos < s->size) {
        FiCmd c;
        int markerBoundary = aoIdx < s->aoCount && s->ao[aoIdx].offset == pos;
        while (aoIdx < s->aoCount && s->ao[aoIdx].offset == pos) ++aoIdx;
        if (aoIdx < s->aoCount && s->ao[aoIdx].offset < pos) return;
        uint32_t n = fi_walk_one(s->data, pos, s->size, &vs, &c);
        if (n == 0) return;
        if (fi_is_pos_load(&c)) {
            if (!fi_grow((void **)&s->posOff, &s->posCap, s->posCount + 1,
                         sizeof(uint32_t))) return;
            s->posOff[s->posCount++] = c.offset + 5;
        }
        if (!markerBoundary && c.op < 8 && s->commandCount &&
            s->commands[s->commandCount - 1].op < 8) {
            s->commands[s->commandCount - 1].size += n;
        } else {
            if (s->commandCount == UINT32_MAX ||
                !fi_grow((void **)&s->commands, &s->commandCap,
                         s->commandCount + 1, sizeof(FiCmd))) return;
            s->commands[s->commandCount++] = c;
        }
        pos += n;
        while (chunkIdx < s->chunkCount && s->chunkEnd[chunkIdx] <= pos) {
            s_diagChunkChecked++;
            if (s->chunkEnd[chunkIdx] == pos) s_diagChunkAligned++;
            else s_diagChunkMisaligned++;
            chunkIdx++;
        }
    }
    while (aoIdx < s->aoCount && s->ao[aoIdx].offset == pos) ++aoIdx;
    s->walkOk = (pos == s->size && s->posCount == s->keyCount &&
                 aoIdx == s->aoCount);
}

static void assert_same_cmd(const FiCmd *a, const FiCmd *b)
{
    assert(a->offset == b->offset);
    assert(a->size == b->size);
    assert(a->op == b->op);
    assert(a->auroraSub == b->auroraSub);
    assert(a->bpReg == b->bpReg);
    assert(a->xfAddr == b->xfAddr);
    assert(a->xfCount == b->xfCount);
}

static void assert_same_walk(const FiStream *candidate, const FiStream *reference,
                             const uint32_t candidateDiag[3],
                             const uint32_t referenceDiag[3])
{
    assert(candidate->walked == reference->walked);
    assert(candidate->walkOk == reference->walkOk);
    assert(candidate->posCount == reference->posCount);
    assert(candidate->aoCount == reference->aoCount);
    for (uint32_t i = 0; i < candidate->aoCount; ++i) {
        assert(candidate->ao[i].offset == reference->ao[i].offset);
        assert(candidate->ao[i].kind == reference->ao[i].kind);
        assert(candidate->ao[i].camera == reference->ao[i].camera);
    }
    for (uint32_t i = 0; i < candidate->posCount; ++i)
        assert(candidate->posOff[i] == reference->posOff[i]);
    uint32_t j = 0;
    for (uint32_t i = 0; i < candidate->commandCount; ++i) {
        const FiCmd *span = &candidate->commands[i];
        assert(j < reference->commandCount);
        if (span->op == GX_LOAD_BP_REG && span->size > 5) {
            assert(span->bpReg == reference->commands[j].bpReg && span->size % 5 == 0);
            for (uint32_t offset = 0; offset < span->size; offset += 5) {
                assert(j < reference->commandCount);
                const FiCmd *c = &reference->commands[j++];
                assert(c->op == GX_LOAD_BP_REG && c->size == 5 && c->bpReg != 0x52);
                assert(c->offset == span->offset + offset);
            }
        } else {
            assert_same_cmd(span, &reference->commands[j++]);
        }
    }
    assert(j == reference->commandCount);
    for (unsigned i = 0; i < 3; ++i) assert(candidateDiag[i] == referenceDiag[i]);
}

static void oracle_u32(uint8_t *data, uint32_t *used, uint32_t value)
{
    data[(*used)++] = (uint8_t)(value >> 24);
    data[(*used)++] = (uint8_t)(value >> 16);
    data[(*used)++] = (uint8_t)(value >> 8);
    data[(*used)++] = (uint8_t)value;
}

static void oracle_pos_load(uint8_t *data, uint32_t *used, uint32_t address)
{
    data[(*used)++] = GX_LOAD_XF_REG;
    oracle_u32(data, used, (11u << 16) | address);
    memset(data + *used, 0, 48);
    *used += 48;
}

static void compare_walkers(const uint8_t *data, uint32_t size,
                            const FiAoMarker *markers, uint32_t markerCount,
                            const uint32_t *chunkEnds, uint32_t chunkCount,
                            uint32_t keyCount, int requireBatch)
{
    FiStream candidate = {0}, reference = {0};
    uint32_t candidateDiag[3], referenceDiag[3];
    unsigned candidateCalls, referenceCalls;

    candidate.data = (uint8_t *)data;
    candidate.size = size;
    candidate.aoCount = markerCount;
    memcpy(candidate.ao, markers, markerCount * sizeof(*markers));
    candidate.chunkEnd = (uint32_t *)chunkEnds;
    candidate.chunkCount = chunkCount;
    candidate.keyCount = keyCount;
    reference = candidate;
    reference.commands = NULL;
    reference.commandCap = 0;
    reference.posOff = NULL;
    reference.posCap = 0;

    s_diagChunkAligned = s_diagChunkChecked = s_diagChunkMisaligned = 0;
    candidateCalls = test_walk_calls;
    fi_walk_stream(&candidate);
    candidateCalls = test_walk_calls - candidateCalls;
    candidateDiag[0] = s_diagChunkAligned;
    candidateDiag[1] = s_diagChunkChecked;
    candidateDiag[2] = s_diagChunkMisaligned;

    s_diagChunkAligned = s_diagChunkChecked = s_diagChunkMisaligned = 0;
    referenceCalls = test_walk_calls;
    fi_walk_stream_reference(&reference);
    referenceCalls = test_walk_calls - referenceCalls;
    referenceDiag[0] = s_diagChunkAligned;
    referenceDiag[1] = s_diagChunkChecked;
    referenceDiag[2] = s_diagChunkMisaligned;

    assert_same_walk(&candidate, &reference, candidateDiag, referenceDiag);
#ifndef MP6_BENCHMARK_WALK
    if (requireBatch) assert(candidateCalls < referenceCalls);
#else
    (void)requireBatch;
    (void)candidateCalls;
    (void)referenceCalls;
#endif
    free(candidate.commands);
    free(candidate.posOff);
    free(reference.commands);
    free(reference.posOff);
}

static void walker_oracle_cases(void)
{
    uint8_t data[4096];
    FiAoMarker markers[FI_AO_MAX];
    uint32_t chunks[32];
    uint32_t used = 0, markerCount = 0, chunkCount = 0;

    memset(markers, 0, sizeof(markers));
    /* A BP run crosses neither camera markers nor GX copy/clear commands.
     * Include mid-command markers and shortened final commands in the oracle. */
    for (unsigned i = 0; i < 6; ++i) {
        data[used++] = GX_LOAD_BP_REG;
        oracle_u32(data, &used, (i == 3 ? 0x52u : 0x40u + i) << 24);
    }
    for (unsigned end = used - 4; end <= used; ++end) {
        for (unsigned offset = 0; offset <= end; ++offset) {
            markers[0].offset = offset;
            chunks[0] = end - offset;
            chunks[1] = end;
            compare_walkers(data, end, markers, 1, chunks, 2, 0, 0);
        }
    }
    used = 0;
    /* Exercise every short NOP span with a marker and a chunk end at every
     * nearby offset.  This includes markers just outside the stream and
     * chunk ends that are stale or beyond the stream. */
    for (unsigned length = 0; length <= 16; ++length) {
        for (unsigned markerOffset = 0; markerOffset <= length + 1; ++markerOffset) {
            for (unsigned chunkOffset = 0; chunkOffset <= length + 1; ++chunkOffset) {
                for (unsigned i = 0; i < length; ++i) data[i] = (uint8_t)(i & 7u);
                memset(markers, 0, sizeof(markers));
                markers[0].offset = markerOffset;
                chunks[0] = chunkOffset;
                chunks[1] = length;
                compare_walkers(data, length, markers, 1, chunks, 2, 0, 0);
            }
        }
    }
    /* The legacy diagnostic accepts captured chunk ends in their supplied
     * order; retain that corner behavior while batching. */
    for (unsigned i = 0; i < 8; ++i) data[i] = (uint8_t)i;
    chunks[0] = 5;
    chunks[1] = 3;
    chunks[2] = 6;
    chunks[3] = 8;
    compare_walkers(data, 8, markers, 0, chunks, 4, 0, 0);

    /* A zero boundary is stale until the first command completes.  The next
     * end (1) must still be aligned, so this catches the boundary-at-zero
     * interaction that a single long run would otherwise miss. */
    for (unsigned i = 0; i < 8; ++i) data[i] = (uint8_t)i;
    chunks[0] = 0;
    chunks[1] = 1;
    chunks[2] = 3;
    chunks[3] = 8;
    compare_walkers(data, 8, markers, 0, chunks, 4, 0, 1);

    used = 0;
    /* The varied byte values all have opcode 0 and must batch. Markers and
     * drain chunks deliberately split the run at observable boundaries. */
    markers[markerCount++].offset = 0;
    for (unsigned i = 0; i < 257; ++i) {
        if (i == 5) markers[markerCount++].offset = used;
        if (i == 128) {
            markers[markerCount++].offset = used;
            markers[markerCount++].offset = used; /* duplicate boundary */
        }
        data[used++] = (uint8_t)(i & 7u);
    }
    chunks[chunkCount++] = 0;       /* preserve the old boundary-at-zero case */
    chunks[chunkCount++] = 64;      /* inside the first raw-NOP run */
    chunks[chunkCount++] = 128;     /* coincident with duplicate AO markers */
    chunks[chunkCount++] = 257;     /* end of the first run */

    /* 0x48/0x4f are GX_CMD_INVL_VC opcodes, not bytes eligible for batching. */
    data[used++] = (uint8_t)GX_CMD_INVL_VC;
    data[used++] = (uint8_t)(GX_CMD_INVL_VC | 7u);
    data[used++] = GX_LOAD_BP_REG;
    data[used++] = 0x52;
    oracle_u32(data, &used, 0x52000000u);
    oracle_pos_load(data, &used, 0);
    for (unsigned i = 0; i < 91; ++i) data[used++] = (uint8_t)(7u - (i & 7u));
    markers[markerCount++].offset = used;
    markers[markerCount++].offset = used; /* duplicate end marker */
    chunks[chunkCount++] = used;
    compare_walkers(data, used, markers, markerCount, chunks, chunkCount, 1, 1);

    /* A marker inside a multi-byte command fails identically; it must not be
     * hidden by the NOP fast path. */
    used = 0;
    data[used++] = GX_LOAD_BP_REG;
    data[used++] = 0x52;
    oracle_u32(data, &used, 0x52000000u);
    memset(markers, 0, sizeof(markers));
    markers[0].offset = 2;
    chunks[0] = used;
    compare_walkers(data, used, markers, 1, chunks, 1, 0, 0);

    /* Out-of-order and beyond-end markers, plus a non-NOP invalid opcode. */
    used = 0;
    for (unsigned i = 0; i < 32; ++i) data[used++] = (uint8_t)(i & 7u);
    memset(markers, 0, sizeof(markers));
    markers[0].offset = 10;
    markers[1].offset = 9;
    chunks[0] = used;
    compare_walkers(data, used, markers, 2, chunks, 1, 0, 1);
    markers[0].offset = used + 1;
    markers[1].offset = used + 1;
    compare_walkers(data, used, markers, 2, chunks, 1, 0, 0);
    data[0] = 0xFF;
    memset(markers, 0, sizeof(markers));
    compare_walkers(data, used, markers, 0, chunks, 1, 0, 0);

    /* A raw-NOP span must stop before a truncated register command, not
     * consume it as padding or turn malformed framing into a valid walk. */
    for (unsigned tail = 0; tail < 2; ++tail) {
        for (unsigned i = 0; i < 32; ++i) data[i] = (uint8_t)(i & 7u);
        data[32] = tail ? GX_LOAD_XF_REG : GX_LOAD_BP_REG;
        chunks[0] = 33;
        compare_walkers(data, 33, markers, 0, chunks, 1, 0, 1);
    }
    puts("Old/new stream walker oracle passed");
}

#ifdef MP6_BENCHMARK_WALK
static void walker_benchmark(void)
{
    uint8_t data[32768];
    FiStream candidate = {0}, reference = {0};
    const unsigned repetitions = 50;
    const uint32_t size = (uint32_t)sizeof(data);

    for (uint32_t i = 0; i < size; ++i) data[i] = (uint8_t)(i & 7u);
    candidate.data = data;
    candidate.size = size;
    candidate.keyCount = 0;
    reference = candidate;
    reference.commands = NULL;
    reference.commandCap = 0;
    reference.posOff = NULL;
    reference.posCap = 0;

    for (unsigned trial = 0; trial < 20; ++trial) {
        clock_t begin;
        double candidateUs, referenceUs;
        if ((trial & 1u) == 0) {
            begin = clock();
            for (unsigned i = 0; i < repetitions; ++i) fi_walk_stream_reference(&reference);
            referenceUs = (double)(clock() - begin) * 1000000.0 /
                          CLOCKS_PER_SEC / repetitions;
            begin = clock();
            for (unsigned i = 0; i < repetitions; ++i) fi_walk_stream(&candidate);
            candidateUs = (double)(clock() - begin) * 1000000.0 /
                          CLOCKS_PER_SEC / repetitions;
        } else {
            begin = clock();
            for (unsigned i = 0; i < repetitions; ++i) fi_walk_stream(&candidate);
            candidateUs = (double)(clock() - begin) * 1000000.0 /
                          CLOCKS_PER_SEC / repetitions;
            begin = clock();
            for (unsigned i = 0; i < repetitions; ++i) fi_walk_stream_reference(&reference);
            referenceUs = (double)(clock() - begin) * 1000000.0 /
                          CLOCKS_PER_SEC / repetitions;
        }
        assert(candidate.walkOk && reference.walkOk);
        printf("WALK trial=%u reference_us=%.3f candidate_us=%.3f\n",
               trial, referenceUs, candidateUs);
    }
    free(candidate.commands);
    free(candidate.posOff);
    free(reference.commands);
    free(reference.posOff);
}
#endif

static uint8_t current[65536], previous[65536], expected[65536];
static uint32_t offsets[256];
static int32_t pairs[256];
static FiPosKey keys[256];
static uint32_t used, positions;
static FiAoMarker markers[FI_AO_MAX];
static uint32_t markerCount;
static uint8_t referenceScratch[65536], candidateBeforeReference[65536];
static FiPreparedPair candidatePairBefore[FI_PAIR_CACHE_MAX];
static uint8_t candidatePairStateBefore[FI_PAIR_CACHE_MAX];

static void mark(unsigned kind) {
    assert(markerCount<FI_AO_MAX);
    markers[markerCount]=(FiAoMarker){0};
    markers[markerCount].offset=used;
    markers[markerCount].kind=kind;
    markers[markerCount++].camera=0;
}

static void put32(uint32_t v) {
    current[used++] = v>>24; current[used++] = v>>16;
    current[used++] = v>>8; current[used++] = v;
}
static void aurora(uint16_t sub, unsigned payload) {
    current[used++] = GX_AURORA;
    current[used++] = sub>>8; current[used++] = sub;
    while (payload--) current[used++] = 0;
}
static void matrix(unsigned slot, unsigned variant) {
    FiMtx m={{{1,0,0,0},{0,1,0,0},{0,0,1,0}}};
    if (variant==2) m.m[0][0]=-1;
    if (variant==3) m.m[1][1]=0;
    current[used++] = GX_LOAD_XF_REG;
    put32((11u<<16)|(slot*12));
    offsets[positions]=used;
    pairs[positions]=variant==5 ? -1 : (int32_t)positions;
    keys[positions].camera=variant==6 ? 1 : 0;
    keys[positions].model=positions;
    keys[positions].ordinal=0;
    keys[positions].valid=1;
    fi_write_mtx(current+used,&m);
    ++positions; used+=48;
    current[used++]=GX_LOAD_XF_REG;
    put32((8u<<16)|(0x400+slot*9));
    for (unsigned n=0;n<9;++n) { wr_bef32(current+used,n%4==0 ? 1.f : 0.f); used+=4; }
}

static void vertices(unsigned n) {
    const unsigned xyz=n&1, stride=xyz ? 12 : 8;
    current[used++]=GX_LOAD_CP_REG;current[used++]=0x50;put32(GX_DIRECT<<9);
    current[used++]=GX_LOAD_CP_REG;current[used++]=0x70;put32(xyz|(GX_F32<<1));
    current[used++]=GX_TRIANGLES;current[used++]=0;current[used++]=3;
    for(unsigned i=0;i<3*stride;++i)current[used++]=0;
    aurora(GX_AURORA_DRAW_SIZED,0);
    current[used++]=GX_TRIANGLES;put32(3*stride);
    for(unsigned i=0;i<3*stride;++i)current[used++]=0;
    aurora(GX_AURORA_DRAW_INDEXED,0);
    current[used++]=GX_TRIANGLES;current[used++]=0;current[used++]=4;put32(6);
    for(unsigned i=0;i<12+4*stride;++i)current[used++]=0;
}

static void malformed_lengths(void) {
    FiStream stream={0};
    stream.data=current;
    FiVtxState state;
    FiCmd command;
    fi_seed_state(&state,&stream);
    assert(!fi_walk_one(NULL,0,0,&state,&command));
    assert(!fi_walk_one(NULL,10,9,&state,&command));
    for (unsigned i=0;i<64;++i) {
        used=0; aurora(GX_AURORA_DRAW_SIZED,0);
        current[used++]=GX_TRIANGLES; put32(UINT32_MAX-i);
        stream.size=used;
        fi_walk_stream(&stream);
        assert(!stream.walkOk);
    }
    const uint32_t counts[]={0x80000000u,0x7ffffffbu,0xfffffffbu,UINT32_MAX};
    for (unsigned i=0;i<sizeof(counts)/sizeof(counts[0]);++i) {
        used=0;
        current[used++]=GX_LOAD_CP_REG;current[used++]=0x50;put32(GX_DIRECT<<9);
        current[used++]=GX_LOAD_CP_REG;current[used++]=0x70;put32(1|(GX_F32<<1));
        aurora(GX_AURORA_DRAW_INDEXED,0);
        current[used++]=GX_TRIANGLES;current[used++]=0;current[used++]=0;
        put32(counts[i]);stream.size=used;
        fi_walk_stream(&stream);assert(!stream.walkOk);
    }
    // Water profiles have different payload lengths. A truncated command
    // must never consume the opcode or matrix of the following draw.
    for (unsigned i = 1; i < 2 * MP6_WATER_COUNT; ++i) {
        if (i == MP6_WATER_COUNT) continue;
        const unsigned p = i < MP6_WATER_COUNT ? i : (i - MP6_WATER_COUNT) | GX2_WATER_BANK;
        unsigned count = GX2WaterFloatCount(p);
        if (p & GX2_WATER_BANK) assert(count == GX2WaterFloatCount(p & ~GX2_WATER_BANK) + 4);
        assert(count >= GX2_WATER_BASE_FLOATS && count <= GX2_WATER_FLOATS && count % 4 == 0);
        used = 0;
        aurora(GX2_BEGIN_WATER, 0);
        current[used++] = (uint8_t)p;
        for (unsigned j = 0; j < count; ++j) put32(0x3f800000);
        assert(fi_walk_one(current, 0, used, &state, &command) == used);
        assert(!fi_walk_one(current, 0, used - 1, &state, &command));
        aurora(GX2_END_WATER, 0);
        stream.size = used;
        fi_walk_stream(&stream);
        assert(stream.walkOk);
    }
    assert(!fi_walk_one(current, 0, 3, &state, &command));
    current[3] = 0;
    assert(!fi_walk_one(current, 0, used, &state, &command));
    current[3] = 255;
    assert(!fi_walk_one(current, 0, used, &state, &command));
    // Exact-sized valid commands pass; truncating one byte fails.
    used=0;vertices(1);stream.size=used;
    fi_walk_stream(&stream);assert(stream.walkOk);
    --stream.size;fi_walk_stream(&stream);assert(!stream.walkOk);
    const unsigned fgCommands[] = {GX2_SET_FOREGROUND_CAPTURE, GX2_MARK_FOREGROUND_CAPTURE,
                                   GX2_REPLAY_FOREGROUND_CAPTURE};
    for (unsigned i = 0; i < sizeof(fgCommands) / sizeof(fgCommands[0]); ++i) {
        used = 0;
        aurora(fgCommands[i], 0);
        put32(17);
        if (fgCommands[i] == GX2_MARK_FOREGROUND_CAPTURE) current[used++] = 1;
        stream.size = used;
        fi_walk_stream(&stream);
        assert(stream.walkOk && stream.commandCount == 1 && stream.commands[0].size == used);
        --stream.size;
        fi_walk_stream(&stream);
        assert(!stream.walkOk);
    }
    free(stream.commands);
    puts("Malformed draw-length overflow and boundary checks passed");
}

static void varied_pair(unsigned n, unsigned trial) {
    /* Real rotation, nonuniform scale and shear; plus translation/rotation
     * cuts, mirrored/zero bases, tiny scales and non-finite inputs. */
    FiTrs a={{0},{1,1,1},{0,0,0,1}}, b=a;
    FiMtx ma,mb;
    unsigned kind=n%12;
    double angle=(trial+n)*.037;
    a.q[1]=sin(angle*.5);a.q[3]=cos(angle*.5);
    b.q[1]=sin((angle+(kind==5 ? .6 : .017))*.5);
    b.q[3]=cos((angle+(kind==5 ? .6 : .017))*.5);
    a.t[0]=n*2.;b.t[0]=a.t[0]+(kind==4 ? 50. : 1.25);
    a.s[1]=1.3;b.s[1]=kind==7 ? 1.4 : 1.3;
    fi_compose(&a,&ma);fi_compose(&b,&mb);
    if (kind==8) { ma.m[0][1]+=.2;mb.m[0][1]+=.21; }
    if (kind==2) { /* handedness flip on even trials, a mirrored pair on odd */
        for(unsigned r=0;r<3;++r)ma.m[r][0]*=-1.;
        if (trial&1) for(unsigned r=0;r<3;++r)mb.m[r][0]*=-1.;
    }
    if (kind==3) { for(unsigned r=0;r<3;++r)mb.m[r][1]=0.; }
    if (kind==9) { ma.m[0][0]=NAN; }
    if (kind==10) { mb.m[1][2]=INFINITY; }
    if (kind==11) { for(unsigned r=0;r<3;++r)ma.m[r][2]*=1.e-9; }
    if (kind==0) ma=mb;
    fi_write_mtx(previous+offsets[n],&ma);
    fi_write_mtx(current+offsets[n],&mb);
}

/* The frozen builder is allowed to write its own output and diagnostics, but
 * it must never use the candidate's resident plan image as scratch.  Keep the
 * reference buffer separate and verify that the candidate owner, plan, memo,
 * AO state, and pair-cache identity survive the reference call unchanged. */
static uint32_t build_reference_scratch(const FiStream *cur, const FiStream *prev,
                                        int interp, double alpha,
                                        uint8_t *bytes, FiAoMarker *marks,
                                        uint32_t *markCount, uint32_t *census,
                                        double *maxima)
{
    uint8_t *candidateBuf = s_replayBuf;
    uint32_t candidateCap = s_replayCap;
    int candidateOwner = s_replayBufOwner;
    FiReplayPlan candidatePlan = s_replayPlan;
    FiReplayMemo candidateMemo = s_replayMemo;
    FiAoMarker candidateAo[FI_AO_MAX];
    uint32_t candidateAoCount = s_replayAoCount;
    uint32_t candidateLength = candidatePlan.valid ? candidatePlan.length : 0;
    uint64_t candidatePairEpoch = s_pairEpoch;
    FiPreparedPair *candidatePair = s_pairCache;
    uint8_t *candidateState = s_pairState;
    uint32_t candidatePairCap = s_pairCacheCap;
    uint32_t candidateStateCap = s_pairStateCap;
    uint32_t candidatePairCount = s_pairCacheCount;
    const FiStream *candidatePairCur = s_pairCacheCur;
    const FiStream *candidatePairPrev = s_pairCachePrev;
    FiReplayPlan planAfterReference;
    FiReplayMemo memoAfterReference;
    uint32_t len;

    assert(candidateLength <= sizeof(candidateBeforeReference));
    if (candidateLength != 0) {
        assert(candidateBuf != NULL && candidateLength <= candidateCap);
        memcpy(candidateBeforeReference, candidateBuf, candidateLength);
    }
    memcpy(candidateAo, s_replayAo, sizeof(candidateAo));
    assert(candidatePairCount <= FI_PAIR_CACHE_MAX);
    if (candidatePairCount != 0) {
        assert(candidatePair != NULL && candidateState != NULL);
        memcpy(candidatePairBefore, candidatePair,
               candidatePairCount * sizeof(candidatePairBefore[0]));
        memcpy(candidatePairStateBefore, candidateState, candidatePairCount);
    }

    s_replayBuf = referenceScratch;
    s_replayCap = sizeof(referenceScratch);
    s_replayBufOwner = FI_REPLAY_BUF_FULL;
    len = fi_build_replay_reference(cur, prev, interp, alpha);
    assert(len > 0 && len <= sizeof(referenceScratch));
    memcpy(bytes, referenceScratch, len);
    if (markCount != NULL) *markCount = s_replayAoCount;
    if (marks != NULL) memcpy(marks, s_replayAo, sizeof(FiAoMarker) * FI_AO_MAX);
    if (census != NULL) {
        census[0] = s_dbgPosSeen;
        census[1] = s_dbgRewritten;
        census[2] = s_dbgSnapUnpaired;
        census[3] = s_dbgSnapCamera;
        census[4] = s_dbgSnapGate;
        census[5] = s_dbgSnapDecompose;
        census[6] = s_dbgVerbatimEq;
        census[7] = s_dbgScaleHold;
        census[8] = s_dbgCopyClear;
    }
    if (maxima != NULL) {
        maxima[0] = s_dbgMaxTrans;
        maxima[1] = s_dbgMinQdot;
        maxima[2] = s_dbgMaxScaleRatio;
        maxima[3] = s_dbgMaxHeldScale;
        maxima[4] = s_dbgMaxRoundTrip;
        maxima[5] = s_dbgMaxAlpha0Err;
    }
    planAfterReference = s_replayPlan;
    memoAfterReference = s_replayMemo;
    /* The reference output is separate, so the resident candidate bytes must
     * still be exactly what they were before the reference call. */
    if (candidateLength != 0)
        assert(memcmp(candidateBuf, candidateBeforeReference, candidateLength) == 0);
    assert(memcmp(&planAfterReference, &candidatePlan, sizeof(candidatePlan)) == 0);
    assert(memcmp(&memoAfterReference, &candidateMemo, sizeof(candidateMemo)) == 0);
    assert(s_pairEpoch == candidatePairEpoch && s_pairCache == candidatePair &&
           s_pairState == candidateState && s_pairCacheCap == candidatePairCap &&
           s_pairStateCap == candidateStateCap && s_pairCacheCount == candidatePairCount &&
           s_pairCacheCur == candidatePairCur && s_pairCachePrev == candidatePairPrev);
    if (candidatePairCount != 0) {
        assert(memcmp(candidatePair, candidatePairBefore,
                      candidatePairCount * sizeof(candidatePairBefore[0])) == 0);
        assert(memcmp(candidateState, candidatePairStateBefore,
                      candidatePairCount) == 0);
    }

    s_replayBuf = candidateBuf;
    s_replayCap = candidateCap;
    s_replayBufOwner = candidateOwner;
    s_replayPlan = candidatePlan;
    s_replayMemo = candidateMemo;
    s_replayAoCount = candidateAoCount;
    memcpy(s_replayAo, candidateAo, sizeof(candidateAo));
    assert(s_replayBuf == candidateBuf && s_replayCap == candidateCap &&
           s_replayBufOwner == candidateOwner &&
           s_replayPlan.valid == candidatePlan.valid &&
           s_replayMemo.valid == candidateMemo.valid &&
           s_replayAoCount == candidateAoCount);
    return len;
}

static void compare_replay(const FiStream *cur, const FiStream *prev, int interp,
                           double alpha) {
    FiAoMarker marks[FI_AO_MAX];
    uint32_t markCount;
    uint32_t census[9];
    double maxima[6];
    fi_replay_memo_invalidate();
    if (s_replayCap) memset(s_replayBuf,0xA5,s_replayCap);
    uint32_t len=build_reference_scratch(cur,prev,interp,alpha,expected,marks,
                                         &markCount,census,maxima);
    assert(len>0 && len<=used);
    fi_replay_memo_invalidate();
    memset(s_replayBuf,0x5A,s_replayCap);
    unsigned walks=test_walk_calls;
#ifdef MP6_FI_REPLAY_TEST
    uint32_t planHitsBefore=s_replayPlanHits;
#endif
    assert(fi_build_replay(cur,prev,interp,alpha)==len);
    assert(test_walk_calls==walks);
    assert(memcmp(expected,s_replayBuf,len)==0);
    assert(s_replayAoCount==markCount && memcmp(marks,s_replayAo,markCount*sizeof(*marks))==0);
    uint32_t after[]={s_dbgPosSeen,s_dbgRewritten,s_dbgSnapUnpaired,s_dbgSnapCamera,
        s_dbgSnapGate,s_dbgSnapDecompose,s_dbgVerbatimEq,s_dbgScaleHold,s_dbgCopyClear};
    double maximaAfter[]={s_dbgMaxTrans,s_dbgMinQdot,s_dbgMaxScaleRatio,s_dbgMaxHeldScale,
                          s_dbgMaxRoundTrip,s_dbgMaxAlpha0Err};
#ifdef MP6_FI_REPLAY_TEST
    /* Plan replay intentionally resets diagnostics before replaying recorded
     * matrix actions; full-builder fallback must still preserve the old
     * diagnostic contract. */
    if (s_replayPlanHits == planHitsBefore) {
        assert(memcmp(census,after,sizeof(census))==0);
        assert(memcmp(maxima,maximaAfter,sizeof(maxima))==0);
    }
#else
    assert(memcmp(census,after,sizeof(census))==0);
    assert(memcmp(maxima,maximaAfter,sizeof(maxima))==0);
#endif
}

#ifdef MP6_FI_REPLAY_TEST
/* Keep the plan checks in the existing native builder/reference fixture.  The
 * stream generator, frozen reference, and AO-marker comparison above are the
 * contract; a second plan-only harness would duplicate them and drift. */
static void plan_fastpath_oracle(FiStream *cur, FiStream *prev)
{
    static uint8_t refBytes[65536];
    FiAoMarker refMarks[FI_AO_MAX];
    uint32_t refLen, refMarkCount, hits;
    FiStream alternate;
    int oldCurSealed = cur->sealed, oldPrevSealed = prev->sealed;
    const double alphas[] = {0.0, 0.13, 0.50, 0.91};

    puts("Replay plan private oracle start");
    test_plan_alloc_fail = 0;
    test_plan_actions_addr = (void **)&s_replayPlan.actions;
    test_plan_template_addr = (void **)&s_replayPlan.templateData;
    cur->sealed = 1;
    prev->sealed = 1;

    /* Retire both memo layers: the first successful call must record a plan,
     * not accidentally inherit an earlier one-entry image. */
    fi_pair_cache_invalidate();
    fi_replay_memo_invalidate();
    assert(fi_build_replay(cur, prev, 1, 0.17) > 0);
    assert(s_replayPlan.valid && s_replayPlan.actionCount > 0);

    /* The full builder records the plan before commit, so commit itself must
     * reject a corrupted action even when replay preflight has not run.  Use
     * an out-of-range output offset and verify the cache is invalidated
     * instead of installing a template containing an out-of-bounds copy. */
    {
        FiReplayPlanAction savedAction = s_replayPlan.actions[0];
        uint32_t savedLength = s_replayPlan.length;
        s_replayPlan.actions[0].outOffset = savedLength;
        fi_replay_plan_commit(cur, prev, 1, savedLength);
        assert(!s_replayPlan.valid);
        s_replayPlan.actions[0] = savedAction;
        fi_pair_cache_invalidate();
        fi_replay_memo_invalidate();
        assert(fi_build_replay(cur, prev, 1, 0.17) > 0);
        assert(s_replayPlan.valid && s_replayPlan.actionCount > 0);
    }

    for (unsigned i = 0; i < sizeof(alphas) / sizeof(alphas[0]); ++i) {
        fi_replay_memo_invalidate();
        refLen = build_reference_scratch(cur, prev, 1, alphas[i],
                                         refBytes, refMarks, &refMarkCount,
                                         NULL, NULL);
        assert(refLen > 0 && refLen < sizeof(refBytes));

        fi_replay_memo_invalidate();
        hits = s_replayPlanHits;
        assert(fi_build_replay(cur, prev, 1, alphas[i]) == refLen);
        assert(s_replayPlanHits == hits + 1);
        assert(memcmp(refBytes, s_replayBuf, refLen) == 0);
        assert(s_replayAoCount == refMarkCount &&
               memcmp(refMarks, s_replayAo,
                      refMarkCount * sizeof(*refMarks)) == 0);
    }

    /* Camera cuts still take the recorded image, but each position action
     * rechecks the live cut gate while replaying it. */
    camera_cut = 1;
    fi_replay_memo_invalidate();
    refLen = build_reference_scratch(cur, prev, 1, .72, refBytes, refMarks,
                                     &refMarkCount, NULL, NULL);
    fi_replay_memo_invalidate();
    hits = s_replayPlanHits;
    assert(fi_build_replay(cur, prev, 1, .72) == refLen);
    assert(s_replayPlanHits == hits + 1);
    assert(memcmp(refBytes, s_replayBuf, refLen) == 0);
    assert(s_replayAoCount == refMarkCount &&
           memcmp(refMarks, s_replayAo,
                  refMarkCount * sizeof(*refMarks)) == 0);
    camera_cut = 0;

    /* Force action recording to fail, then force only template commit to
     * fail. Both paths must return the exact full-builder image. */
    fi_pair_cache_invalidate();
    fi_replay_memo_invalidate();
    /* Retained-capacity builds keep valid storage across invalidation.  Zero
     * the selected capacity so the injected failure is a real grow failure,
     * not a pre-grow rejection while the existing buffer is still enough. */
    s_replayPlan.actionCap = 0;
    test_plan_template_addr = NULL; /* action-array growth only */
    test_plan_alloc_fail = 1;
    compare_replay(cur, prev, 1, .31);
    assert(!s_replayPlan.valid);
    test_plan_alloc_fail = 0;
    test_plan_template_addr = (void **)&s_replayPlan.templateData;
    fi_replay_memo_invalidate();
    assert(fi_build_replay(cur, prev, 1, .31) > 0);
    assert(s_replayPlan.valid);

    fi_pair_cache_invalidate();
    fi_replay_memo_invalidate();
    s_replayPlan.templateCap = 0;
    test_plan_actions_addr = NULL; /* template growth/commit only */
    test_plan_alloc_fail = 1;
    compare_replay(cur, prev, 1, .37);
    assert(!s_replayPlan.valid);
    test_plan_alloc_fail = 0;
    test_plan_actions_addr = (void **)&s_replayPlan.actions;
    fi_replay_memo_invalidate();
    assert(fi_build_replay(cur, prev, 1, .37) > 0);
    assert(s_replayPlan.valid);

    /* Unsealed current streams are never eligible for a plan. */
    cur->sealed = 0;
    fi_replay_memo_invalidate();
    compare_replay(cur, prev, 1, .41);
    assert(!s_replayPlan.valid);
    cur->sealed = 1;

    /* Pair-cache invalidation is the central plan epoch boundary. */
    fi_replay_memo_invalidate();
    assert(fi_build_replay(cur, prev, 1, .47) > 0);
    assert(s_replayPlan.valid);
    fi_pair_cache_invalidate();
    assert(!s_replayPlan.valid);
    hits = s_replayPlanHits;
    compare_replay(cur, prev, 1, .47);
    assert(s_replayPlanHits == hits);

    /* A different stream object is an identity miss despite identical bytes,
     * keys, commands, and backing storage. */
    alternate = *cur;
    fi_replay_memo_invalidate();
    assert(fi_build_replay(cur, prev, 1, .53) > 0);
    assert(s_replayPlan.valid);
    hits = s_replayPlanHits;
    compare_replay(&alternate, prev, 1, .53);
    assert(s_replayPlanHits == hits);
    fi_pair_cache_invalidate();

    /* Diagnostics disable the plan path; compare_replay still checks exact
     * bytes/AO and the miss path retains the full-builder diagnostics. */
    fi_replay_memo_invalidate();
    assert(fi_build_replay(cur, prev, 1, .59) > 0);
    assert(s_replayPlan.valid);
    hits = s_replayPlanHits;
    s_diag = 3;
    compare_replay(cur, prev, 1, .59);
    assert(s_replayPlanHits == hits);
    s_diag = 0;

    test_plan_alloc_fail = 0;
    test_plan_actions_addr = (void **)&s_replayPlan.actions;
    test_plan_template_addr = (void **)&s_replayPlan.templateData;
    cur->sealed = oldCurSealed;
    prev->sealed = oldPrevSealed;
    assert(s_replayPlanBuilds > 0 && s_replayPlanHits > 0 &&
           s_replayPlanMisses > 0 && s_replayPlanInvalidates > 0);
    printf("Replay plan counters builds=%u hits=%u misses=%u invalidates=%u\n",
           s_replayPlanBuilds, s_replayPlanHits, s_replayPlanMisses,
           s_replayPlanInvalidates);
    puts("Replay plan byte/marker/cut/fallback oracle passed");
}

#ifdef MP6_FI_REPLAY_PLAN_RETAINED_CAPACITY
static void plan_capacity_lifecycle_oracle(FiStream *cur, FiStream *prev)
{
    void *savedActions, *savedTemplate;
    uint32_t savedActionCap, savedTemplateCap;
    int oldCurSealed = cur->sealed, oldPrevSealed = prev->sealed;

    puts("Replay plan retained-capacity oracle start");
    test_plan_actions_addr = (void **)&s_replayPlan.actions;
    test_plan_template_addr = (void **)&s_replayPlan.templateData;
    test_plan_alloc_fail = 0;
    cur->sealed = 1;
    prev->sealed = 1;

    fi_pair_cache_invalidate();
    fi_replay_memo_invalidate();
    assert(fi_build_replay(cur, prev, 1, .23) > 0);
    assert(s_replayPlan.valid && s_replayPlan.actions != NULL &&
           s_replayPlan.templateData != NULL);
    savedActions = s_replayPlan.actions;
    savedTemplate = s_replayPlan.templateData;
    savedActionCap = s_replayPlan.actionCap;
    savedTemplateCap = s_replayPlan.templateCap;
    assert(savedActionCap <= FI_REPLAY_PLAN_CACHE_MAX_ACTIONS);
    assert(savedTemplateCap <= FI_REPLAY_PLAN_CACHE_MAX_BYTES);

    /* Repeated pair invalidation must clear identity/validity without
     * reallocating the bounded arrays. */
    for (unsigned i = 0; i < 32; ++i) {
        fi_pair_cache_invalidate();
        assert(!s_replayPlan.valid);
        assert(s_replayPlan.actions == savedActions &&
               s_replayPlan.templateData == savedTemplate &&
               s_replayPlan.actionCap == savedActionCap &&
               s_replayPlan.templateCap == savedTemplateCap);
        fi_replay_memo_invalidate();
        assert(fi_build_replay(cur, prev, 1, .11 + i * .01) > 0);
        assert(s_replayPlan.valid && s_replayPlan.actions == savedActions &&
               s_replayPlan.templateData == savedTemplate &&
               s_replayPlan.actionCap == savedActionCap &&
               s_replayPlan.templateCap == savedTemplateCap);
    }

    /* Action recording and template commit failures both retain capacity and
     * return the exact full-builder image.  Force each selected capacity to
     * zero first: with retained storage, this proves the hook rejects a real
     * realloc/grow request rather than an already-satisfied request. */
    fi_pair_cache_invalidate();
    fi_replay_memo_invalidate();
    s_replayPlan.actionCap = 0;
    test_plan_template_addr = NULL;
    test_plan_alloc_fail = 1;
    compare_replay(cur, prev, 1, .31);
    assert(!s_replayPlan.valid && s_replayPlan.actions == savedActions &&
           s_replayPlan.templateData == savedTemplate &&
           s_replayPlan.actionCap == 0);
    test_plan_alloc_fail = 0;
    s_replayPlan.actionCap = savedActionCap;
    test_plan_template_addr = (void **)&s_replayPlan.templateData;
    fi_replay_memo_invalidate();
    assert(fi_build_replay(cur, prev, 1, .31) > 0);
    assert(s_replayPlan.valid && s_replayPlan.actions == savedActions &&
           s_replayPlan.templateData == savedTemplate);

    fi_pair_cache_invalidate();
    fi_replay_memo_invalidate();
    s_replayPlan.templateCap = 0;
    test_plan_actions_addr = NULL;
    test_plan_alloc_fail = 1;
    compare_replay(cur, prev, 1, .37);
    assert(!s_replayPlan.valid && s_replayPlan.actions == savedActions &&
           s_replayPlan.templateData == savedTemplate &&
           s_replayPlan.templateCap == 0);
    test_plan_alloc_fail = 0;
    s_replayPlan.templateCap = savedTemplateCap;
    test_plan_actions_addr = (void **)&s_replayPlan.actions;
    fi_replay_memo_invalidate();
    assert(fi_build_replay(cur, prev, 1, .37) > 0);
    assert(s_replayPlan.valid && s_replayPlan.actions == savedActions &&
           s_replayPlan.templateData == savedTemplate);

    /* A large non-matrix command census must not consume the matrix-action
     * ceiling.  Separate BP writes with vertex-cache invalidations
     * followed by one position matrix, so commandCount exceeds the ceiling
     * while the recorded matrix action count remains tiny. */
    {
        static uint8_t censusData[65536], censusExpected[65536];
        static uint32_t censusPosOff[1];
        static FiPosKey censusKeys[1];
        FiStream census = {0};
        uint32_t censusUsed = 0, referenceLen, candidateLen;
        unsigned i;

        for (i = 0; i < FI_REPLAY_PLAN_CACHE_MAX_ACTIONS + 1u; ++i) {
            censusData[censusUsed++] = GX_CMD_INVL_VC;
            censusData[censusUsed++] = GX_LOAD_BP_REG;
            censusData[censusUsed++] = 0;
            censusData[censusUsed++] = 0;
            censusData[censusUsed++] = 0;
            censusData[censusUsed++] = 0;
        }
        censusPosOff[0] = censusUsed + 5;
        censusData[censusUsed++] = GX_LOAD_XF_REG;
        censusData[censusUsed++] = 0;
        censusData[censusUsed++] = 0x0B;
        censusData[censusUsed++] = 0;
        censusData[censusUsed++] = 0;
        memset(censusData + censusUsed, 0, 48);
        censusUsed += 48;
        censusKeys[0] = (FiPosKey){0};
        censusKeys[0].valid = 1;
        census.data = censusData;
        census.size = censusUsed;
        census.posOff = censusPosOff;
        census.posCap = 1;
        census.posKey = censusKeys;
        census.keyCount = 1;
        census.sealed = 1;
        fi_walk_stream(&census);
        assert(census.walkOk && census.commandCount >
               FI_REPLAY_PLAN_CACHE_MAX_ACTIONS && census.posCount == 1);

        fi_replay_memo_invalidate();
        referenceLen = build_reference_scratch(&census, NULL, 0, .41,
                                               censusExpected, NULL, NULL,
                                               NULL, NULL);
        assert(referenceLen > 0 && referenceLen < sizeof(censusExpected));
        fi_pair_cache_invalidate();
        fi_replay_memo_invalidate();
        candidateLen = fi_build_replay(&census, NULL, 0, .41);
        assert(candidateLen == referenceLen &&
               memcmp(censusExpected, s_replayBuf, referenceLen) == 0);
        assert(s_replayPlan.valid && s_replayPlan.actionCount > 0 &&
               s_replayPlan.actionCount <= FI_REPLAY_PLAN_CACHE_MAX_ACTIONS);
        free(census.commands);
    }

    /* The bounded record helper itself must fail closed when the actual
     * matrix-action census is over the limit.  This avoids allocating a
     * multi-hundred-kilobyte synthetic stream merely to exercise the guard. */
    {
        FiCmd matrixCmd = {0};
        matrixCmd.offset = 0;
        matrixCmd.size = 53;
        matrixCmd.op = GX_LOAD_XF_REG;
        matrixCmd.xfAddr = 0;
        matrixCmd.xfCount = 12;
        fi_pair_cache_invalidate();
        fi_replay_memo_invalidate();
        /* Saturating the real action counter models the next matrix action
         * beyond the bounded record budget without fabricating commandCount
         * or allocating a giant synthetic stream. */
        s_replayPlan.actionCount = FI_REPLAY_PLAN_CACHE_MAX_ACTIONS;
        assert(!fi_replay_plan_record_action(
            &matrixCmd, 0, 0, FI_PLAN_POS,
            FI_REPLAY_PLAN_CACHE_MAX_ACTIONS + 1u));
        assert(!s_replayPlan.valid &&
               s_replayPlan.actionCount == FI_REPLAY_PLAN_CACHE_MAX_ACTIONS);
    }
    fi_replay_memo_invalidate();
    assert(fi_build_replay(cur, prev, 1, .41) > 0);
    assert(s_replayPlan.valid && s_replayPlan.actions == savedActions &&
           s_replayPlan.templateData == savedTemplate &&
           s_replayPlan.actionCap == savedActionCap &&
           s_replayPlan.templateCap == savedTemplateCap);

    /* Unsealed windows cannot commit a plan but keep the bounded storage. */
    cur->sealed = 0;
    fi_replay_memo_invalidate();
    compare_replay(cur, prev, 1, .53);
    assert(!s_replayPlan.valid && s_replayPlan.actions == savedActions &&
           s_replayPlan.templateData == savedTemplate);
    cur->sealed = 1;

#ifdef FI_REPLAY_PLAN_FIFO_MAX_BYTES
    {
        const uint8_t normal[41] = {GX_LOAD_XF_REG, 0, 8, 4, 0,
            [5] = 0x3f, [6] = 0x80, [21] = 0x3f, [22] = 0x80, [37] = 0x3f, [38] = 0x80};
        const uint32_t loads = FI_REPLAY_PLAN_CACHE_MAX_ACTIONS + 1u;
        FiStream large = {.size = FI_REPLAY_PLAN_CACHE_MAX_BYTES + 1u, .sealed = 1};
        uint8_t *original = calloc(large.size, 1);
        uint8_t *savedReplay = s_replayBuf;
        const uint32_t savedReplayCap = s_replayCap;
        const int savedMode = s_presentOrder.windowMode;

        large.data = malloc(large.size);
        assert(original && large.data);
        /* Real XF normal loads followed by a span of GX NOPs. */
        for (uint32_t i = 0; i < loads; ++i)
            memcpy(original + i * sizeof(normal), normal, sizeof(normal));
        memcpy(large.data, original, large.size);
        fi_walk_stream(&large);
        assert(large.walkOk && large.commandCount == loads + 1u);

        s_replayBuf = NULL;
        s_replayCap = 0;
        s_presentOrder.windowMode = FI_SMOOTH_IMMEDIATE;
        assert(fi_build_replay(&large, NULL, 0, 0.0) == large.size);
        assert(!s_replayPlan.valid && s_replayPlan.actionCap <= FI_REPLAY_PLAN_CACHE_MAX_ACTIONS &&
               s_replayPlan.templateCap <= FI_REPLAY_PLAN_CACHE_MAX_BYTES);
        assert(memcmp(s_replayBuf, original, large.size) == 0);

        fi_replay_memo_invalidate();
        s_presentOrder.windowMode = FI_SMOOTH_FIFO;
        assert(fi_build_replay(&large, NULL, 0, 0.0) == large.size);
        assert(s_replayPlan.valid && s_replayPlan.largeFifo && s_replayPlan.actionCount == loads);
        assert(s_replayPlan.actionCap <= FI_REPLAY_PLAN_FIFO_MAX_ACTIONS &&
               s_replayPlan.templateCap <= FI_REPLAY_PLAN_FIFO_MAX_BYTES);
        assert(memcmp(s_replayBuf, original, large.size) == 0);

        fi_replay_memo_invalidate();
        const uint32_t hits = s_replayPlanHits;
        assert(fi_build_replay(&large, NULL, 0, 0.0) == large.size);
        assert(s_replayPlanHits == hits + 1u);
        assert(memcmp(s_replayBuf, original, large.size) == 0);
        assert(memcmp(large.data, original, large.size) == 0);

        fi_pair_cache_invalidate();
        fi_replay_plan_release();
        free(s_replayBuf);
        s_replayBuf = savedReplay;
        s_replayCap = savedReplayCap;
        s_presentOrder.windowMode = savedMode;
        free(large.commands);
        free(large.data);
        free(original);
        puts("Large FIFO-owned replay plan oracle passed");
    }
#endif

    test_plan_alloc_fail = 0;
    test_plan_actions_addr = (void **)&s_replayPlan.actions;
    test_plan_template_addr = (void **)&s_replayPlan.templateData;
    cur->sealed = oldCurSealed;
    prev->sealed = oldPrevSealed;
    printf("Retained plan storage actions=%u template_bytes=%u invalidation_cycles=32\n",
           savedActionCap, savedTemplateCap);
    puts("Replay plan retained-capacity/lifecycle oracle passed");
}
#endif
#endif

static void assert_replay_memo_hit(const FiStream *cur, const FiStream *prev,
                                   int interp, double firstAlpha,
                                   double secondAlpha)
{
    FiAoMarker marks[FI_AO_MAX];
    uint32_t firstLen, secondLen, markCount;
    uint32_t builds, hits;
    /* Start from a retired entry so this proves one full build followed by a
     * hit, rather than accidentally inheriting a prior test's output. */
    fi_pair_cache_invalidate();
    firstLen = fi_build_replay(cur, prev, interp, firstAlpha);
    assert(firstLen > 0 && s_replayMemo.valid);
    memcpy(expected, s_replayBuf, firstLen);
    markCount = s_replayAoCount;
    memcpy(marks, s_replayAo, sizeof(marks));
    builds = s_replayMemoBuilds;
    hits = s_replayMemoHits;
    secondLen = fi_build_replay(cur, prev, interp, secondAlpha);
    assert(secondLen == firstLen);
    assert(s_replayMemoBuilds == builds);
    assert(s_replayMemoHits == hits + 1);
    assert(memcmp(expected, s_replayBuf, firstLen) == 0);
    assert(s_replayAoCount == markCount &&
           memcmp(marks, s_replayAo, sizeof(marks)) == 0);
}

static void assert_replay_memo_miss(const FiStream *cur, const FiStream *prev,
                                    int interp, double alpha)
{
    uint32_t builds, hits;
    fi_pair_cache_invalidate();
    assert(fi_build_replay(cur, prev, interp, alpha) > 0);
    builds = s_replayMemoBuilds;
    hits = s_replayMemoHits;
    assert(fi_build_replay(cur, prev, interp, alpha + .25) > 0);
    assert(s_replayMemoBuilds == builds + 1);
    assert(s_replayMemoHits == hits);
    assert(!s_replayMemo.valid);
}

#ifdef MP6_FI_REPLAY_TEST
static void plan_camera_memo_transition_oracle(FiStream *cur, FiStream *prev)
{
    static uint8_t expectedBytes[65536];
    uint32_t expectedLen, candidateLen;
    uint32_t builds, hits, copies;
    unsigned actionIndex, byteIndex;
    int oldCut = camera_cut;
    int oldCurSealed = cur->sealed, oldPrevSealed = prev->sealed;

    puts("Replay plan stable/unstable/stable oracle start");
    camera_cut = 0;
    cur->sealed = 1;
    prev->sealed = 1;
    fi_pair_cache_invalidate();
    fi_replay_memo_invalidate();
    assert(fi_build_replay(cur, prev, 1, .11) > 0);
    assert(s_replayMemo.valid && s_replayPlan.valid);
    builds = s_replayMemoBuilds;
    hits = s_replayMemoHits;
    copies = s_replayPlanTemplateCopies;

    /* Keep the candidate's resident plan owner live while the reference runs
     * in scratch.  If POS/NRM restoration is removed, this independent
     * comparison must fail instead of comparing the same stale buffer twice. */
    assert(s_replayBufOwner == FI_REPLAY_BUF_PLAN);
    /* Deliberately poison each resident matrix payload.  The plan replay must
     * restore the current stream's original POS/NRM bytes before the cut
     * policy decides whether to rewrite them; otherwise the negative control
     * can accidentally pass when two consecutive frames happen to match. */
    for (actionIndex = 0; actionIndex < s_replayPlan.actionCount; ++actionIndex) {
        const FiReplayPlanAction *action = &s_replayPlan.actions[actionIndex];
        uint32_t bytes = action->kind == FI_PLAN_POS ? 48u : 36u;
        for (byteIndex = 0; byteIndex < bytes; ++byteIndex)
            s_replayBuf[action->outOffset + 5 + byteIndex] =
                (uint8_t)(0xA0u + ((actionIndex * 17u + byteIndex) & 0x3Fu));
    }
    camera_cut = 1;
    expectedLen = build_reference_scratch(cur, prev, 1, .37, expectedBytes,
                                          NULL, NULL, NULL, NULL);
    assert(expectedLen > 0 && expectedLen < sizeof(expectedBytes));
    candidateLen = fi_build_replay(cur, prev, 1, .37);
    assert(candidateLen == expectedLen &&
           memcmp(expectedBytes, s_replayBuf, expectedLen) == 0);
    assert(!s_replayMemo.valid);
    assert(s_replayMemoBuilds == builds && s_replayMemoHits == hits);
    assert(s_replayPlanTemplateCopies == copies);

    /* A stable camera immediately after the cut must still use the same
     * resident plan layout, and must not inherit the cut frame's verbatim
     * matrix payloads. */
    camera_cut = 0;
    expectedLen = build_reference_scratch(cur, prev, 1, .83, expectedBytes,
                                          NULL, NULL, NULL, NULL);
    assert(expectedLen > 0 && expectedLen < sizeof(expectedBytes));
    candidateLen = fi_build_replay(cur, prev, 1, .83);
    assert(candidateLen == expectedLen &&
           memcmp(expectedBytes, s_replayBuf, expectedLen) == 0);
    assert(!s_replayMemo.valid);
    assert(s_replayPlanTemplateCopies == copies);

#ifdef MP6_BENCHMARK_PLAN
    {
        const unsigned windows = 400;
        const unsigned replays = 8;
        clock_t begin;
        double coldUs, warmUs;
        uint32_t copiesAtStart, coldCopies, warmCopies;

        /* Compare the old ownership transition (template copy on every
         * replay) with the resident-plan path.  Both runs execute the same
         * matrix actions and are byte-checked by the oracle above. */
        copiesAtStart = s_replayPlanTemplateCopies;
        begin = clock();
        for (unsigned window = 0; window < windows; ++window) {
            for (unsigned replay = 0; replay < replays; ++replay) {
                s_replayMemo.valid = 0;
                s_replayBufOwner = FI_REPLAY_BUF_MEMO;
                assert(fi_build_replay(cur, prev, 1,
                                       ((double)replay + .5) / replays) > 0);
            }
        }
        coldUs = (double)(clock() - begin) * 1000000.0 / CLOCKS_PER_SEC /
                 (double)(windows * replays);
        coldCopies = s_replayPlanTemplateCopies - copiesAtStart;

        begin = clock();
        for (unsigned window = 0; window < windows; ++window) {
            for (unsigned replay = 0; replay < replays; ++replay) {
                s_replayMemo.valid = 0;
                s_replayBufOwner = FI_REPLAY_BUF_PLAN;
                assert(fi_build_replay(cur, prev, 1,
                                       ((double)replay + .5) / replays) > 0);
            }
        }
        warmUs = (double)(clock() - begin) * 1000000.0 / CLOCKS_PER_SEC /
                 (double)(windows * replays);
        warmCopies = s_replayPlanTemplateCopies - copiesAtStart - coldCopies;
        printf("PLAN_OWNER replays=%u cold_us=%.3f warm_us=%.3f "
               "cold_template_copies=%u warm_template_copies=%u\n",
               replays, coldUs, warmUs, coldCopies, warmCopies);
    }
#endif

    camera_cut = oldCut;
    cur->sealed = oldCurSealed;
    prev->sealed = oldPrevSealed;
    puts("Replay plan stable/unstable/stable oracle passed");
}
#endif

#ifdef MP6_BENCHMARK_MEMO
static void memo_component_benchmark(const FiStream *cur, const FiStream *prev)
{
    static const unsigned replayCounts[] = {1, 2, 4, 8};
    const unsigned windows = 1000;
    for (unsigned ci = 0; ci < sizeof(replayCounts) / sizeof(replayCounts[0]); ++ci) {
        const unsigned count = replayCounts[ci];
        double fullUs, memoUs;
        clock_t begin;
        fi_replay_memo_invalidate();
        begin = clock();
        for (unsigned window = 0; window < windows; ++window) {
            for (unsigned replay = 0; replay < count; ++replay) {
                fi_replay_memo_invalidate();
                assert(fi_build_replay(cur, prev, 0,
                                       ((double)replay + .5) / count) > 0);
            }
        }
        fullUs = (double)(clock() - begin) * 1000000.0 / CLOCKS_PER_SEC /
                 (double)(windows * count);
        fi_replay_memo_invalidate();
        begin = clock();
        for (unsigned window = 0; window < windows; ++window) {
            fi_replay_memo_invalidate();
            for (unsigned replay = 0; replay < count; ++replay)
                assert(fi_build_replay(cur, prev, 0,
                                       ((double)replay + .5) / count) > 0);
        }
        memoUs = (double)(clock() - begin) * 1000000.0 / CLOCKS_PER_SEC /
                 (double)(windows * count);
        printf("MEMO_COMPONENT_ONLY replays=%u full_us=%.3f memo_us=%.3f\n",
               count, fullUs, memoUs);
    }
}
#endif

/* A model drawn with a negative scale (Body Builder's right-hand lever
 * machines: scale (-1,1,1)) has a mirrored modelview. It must interpolate
 * like its unmirrored twin, reflected, instead of staying at tick N while the
 * rest of the scene is drawn between ticks. A handedness flip stays verbatim. */
static void mirrored_pair_oracle(void) {
    for (unsigned axis=0;axis<3;++axis) {
        FiTrs a={{1,2,-300},{1,1.3,1},{.98,.1,.15,0}}, b=a, ta, tb, to, plain;
        FiMtx ma,mb,ra,rb,o,p;
        FiPreparedPair pair;
        double n=sqrt(.98*.98+.1*.1+.15*.15);
        for(unsigned i=0;i<4;++i){a.q[i]/=n;}
        b=a; b.t[0]+=1.5; b.t[2]-=4.; b.q[3]=.02;
        n=sqrt(b.q[0]*b.q[0]+b.q[1]*b.q[1]+b.q[2]*b.q[2]+b.q[3]*b.q[3]);
        for(unsigned i=0;i<4;++i){b.q[i]/=n;}
        fi_compose(&a,&ma);fi_compose(&b,&mb);
        /* reflect the model's own axis: modelview * diag(...,-1,...) */
        ra=ma;rb=mb;
        for(unsigned r=0;r<3;++r){ra.m[r][axis]*=-1.;rb.m[r][axis]*=-1.;}
        assert(fi_decompose(&ra,&ta)&&ta.mirror);
        assert(fi_decompose(&rb,&tb)&&tb.mirror);
        fi_compose(&tb,&o);
        for(unsigned r=0;r<3;++r)for(unsigned c=0;c<4;++c)assert(fabs(o.m[r][c]-rb.m[r][c])<1e-9);
        for (double alpha=-1.;alpha<=0.;alpha+=.25) {
            fi_advance(&ta,&tb,alpha,0,&to);fi_compose(&to,&o);
            fi_advance(&a,&b,alpha,0,&plain);fi_compose(&plain,&p);
            for(unsigned r=0;r<3;++r)p.m[r][axis]*=-1.;
            for(unsigned r=0;r<3;++r)for(unsigned c=0;c<4;++c)assert(fabs(o.m[r][c]-p.m[r][c])<1e-6);
        }
        uint8_t pa[48],pb[48];
        fi_write_mtx(pa,&ra);fi_write_mtx(pb,&rb);
        assert(fi_prepare_pair(pa,pb,&pair)==FI_PAIR_READY);
        fi_write_mtx(pa,&ma);
        assert(fi_prepare_pair(pa,pb,&pair)==FI_PAIR_INVALID);
    }
    puts("Mirrored matrix pair oracle passed");
}

#ifdef MP6_FI_DEMAND_WINDOW_TEST
static void demand_tex_matrix(unsigned slot, float u)
{
    const float values[8] = {1, 0, 0, u, 0, 1, 0, 0};
    current[used++] = GX_LOAD_XF_REG;
    put32((7u << 16) | (0x78u + 12u * slot));
    for (unsigned i = 0; i < 8; ++i) {
        wr_bef32(current + used, values[i]);
        used += 4;
    }
}

static FiStream *demand_seal(unsigned pose, int malformed, uint64_t sealNs)
{
    used = positions = 0;
    memset(keys, 0, 2 * sizeof(*keys));
    matrix(0, 0);
    matrix(1, 0);
    wr_bef32(current + offsets[0] + 12, 4.0f * pose);
#ifdef MP6_FI_PRESENT_WINDOW_TEST
    if (test_present_clock_active) {
        /* An authored normal that the interpolator would replace. */
        wr_bef32(current + offsets[0] + 48 + 5, 0.25f + 0.125f * pose);
    }
#endif
    demand_tex_matrix(0, 0.02f * pose);
    demand_tex_matrix(1, 0.04f * pose);
    vertices(1);
    current[used++] = malformed ? 0xff : GX_NOP;

    s_active = 1;
    s_cur = s_latest == 0 ? 1 : 0;
    FiStream *stream = &s_streams[s_cur];
    fi_stream_reset(stream);
    assert(fi_grow((void **)&stream->data, &stream->cap, used, 1));
    memcpy(stream->data, current, used);
    stream->size = used;
    assert(fi_grow((void **)&stream->posKey, &stream->keyCap, positions, sizeof(*keys)));
    memcpy(stream->posKey, keys, positions * sizeof(*keys));
    stream->keyCount = positions;
#ifdef _WIN32
    /* The second load supplies the private receiver's texture matrix. */
    stream->rtTextureCount = 2;
    assert(fi_grow((void **)&stream->rtTextureAliases, &stream->rtTextureAliasCap,
                   1, sizeof(*stream->rtTextureAliases)));
    stream->rtTextureAliases[0] = (FiRtTextureAlias){.visible = 0, .material = 1};
    stream->rtTextureAliasCount = 1;
#endif
    test_sealing = 1;
    set_test_clock(&sealNs, 1);
    mp6_fi_note_frame_end();
    assert(test_clock_left == 0);
    test_sealing = 0;
    return stream;
}

static void assert_demand_stats(Mp6FiWalkStatus status, unsigned positionsExpected)
{
    const unsigned walks = test_walk_calls;
    const long failures = s_censusSealWalkFail;
    for (unsigned read = 0; read < 3; ++read) {
        Mp6FiStats stats;
        mp6_fi_stats_get(&stats);
        assert(stats.walkStatus == status && stats.posCount == positionsExpected);
    }
    assert(test_walk_calls == walks && s_censusSealWalkFail == failures);
}

static uint32_t demand_replay(double alpha)
{
    const FiStream *cur = &s_streams[s_latest], *prev = &s_streams[s_prev];
    const int interp = prev->walkOk;
    uint32_t bytes = fi_build_replay(cur, prev, interp, alpha);
    if (interp && bytes) fi_tex_rewrite(cur, prev, alpha);
    return bytes;
}

static void demand_equivalence(int badPrevious, int badCurrent, int preparePrevious)
{
    const double alpha = 0.44;
    demand_seal(1, badPrevious, 1000);
    fi_prepare_window(); /* The eager seal path. */
    demand_seal(2, badCurrent, 2000);
    fi_prepare_window();
    uint8_t eager[1024];
    const uint32_t eagerBytes = demand_replay(alpha);
    assert(eagerBytes <= sizeof(eager));
    if (eagerBytes) memcpy(eager, s_replayBuf, eagerBytes);
    mp6_fi_savestate_reset();

    const long priorFailures = s_censusSealWalkFail;
    FiStream *prev = demand_seal(1, badPrevious, 1000);
    if (preparePrevious == 1) fi_walk_stream(prev); /* already inspected */
    if (preparePrevious == 2) fi_prepare_window();  /* already replayed */
    FiStream *cur = demand_seal(2, badCurrent, 2000);
    assert(!cur->walked);
    assert_demand_stats(MP6_FI_WALK_DEFERRED, 2);
    fi_prepare_window();
    const unsigned walks = test_walk_calls;
    for (unsigned i = 0; i < 3; ++i) fi_prepare_window();
    assert(test_walk_calls == walks);
    assert(s_censusSealWalkFail - priorFailures == badPrevious + badCurrent);
    assert(prev->walkOk == !badPrevious && cur->walkOk == !badCurrent);
    assert_demand_stats(badCurrent ? MP6_FI_WALK_FAILED : MP6_FI_WALK_OK,
                        badCurrent ? 0 : 2);
    const uint32_t lazyBytes = demand_replay(alpha);
    assert(lazyBytes == eagerBytes && (!lazyBytes || !memcmp(eager, s_replayBuf, lazyBytes)));
    if (!badPrevious && !badCurrent) {
        assert(cur->prevPos[0] == 0 && cur->prevPos[1] == 1);
        assert(cur->texCount == 2 && s_texPairCount == 2 && s_texOutCount == 2);
        const float tickTranslation = rd_bef32(cur->data + cur->posOff[0] + 12);
        assert(rd_bef32(s_replayBuf + 17) != tickTranslation);
        const float tickU = rd_bef32(cur->data + cur->commands[cur->texCommands[0]].offset + 17);
        assert(rd_bef32(s_replayBuf + s_texOut[0].out + 17) != tickU);
#ifdef _WIN32
        assert(!memcmp(s_replayBuf + s_texOut[0].out + 5,
                       s_replayBuf + s_texOut[1].out + 5, 32));
#endif
    } else {
        assert(s_texPairCount == 0);
    }
    mp6_fi_savestate_reset();
    assert_demand_stats(MP6_FI_WALK_NONE, 0);
}

static void demand_window_cases(void)
{
    for (int prev = 0; prev < 3; ++prev) demand_equivalence(0, 0, prev);
    demand_equivalence(1, 0, 0);
    demand_equivalence(0, 1, 0);

    /* One skipped tick leaves the correct previous raw stream after reuse.
     * An older malformed window can expire without ever being parsed. */
    const long failures = s_censusSealWalkFail;
    FiStream *expired = demand_seal(0, 1, 1000);
    FiStream *prev = demand_seal(1, 0, 2000);
    FiStream *cur = demand_seal(2, 0, 3000);
    assert(cur == expired && !cur->walked && !prev->walked);
    assert_demand_stats(MP6_FI_WALK_DEFERRED, 2);
    fi_prepare_window();
    assert(cur->walkOk && prev->walkOk && cur->prevPos[0] == 0);
    assert(s_censusSealWalkFail == failures);
    fi_capture_fail();
    assert_demand_stats(MP6_FI_WALK_NONE, 0);
    mp6_fi_savestate_reset();

    demand_seal(1, 0, 2000);
    cur = demand_seal(2, 0, 3000);
    s_lagFifoNs = 0;
    s_replayBudgetNs = 3500;
    const uint64_t firstClock[] = {8000, 9000};
    set_test_clock(firstClock, 2);
    /* Budget remaining at 8000 is zero, so this is admitted. Recharging
     * the entire original budget here would incorrectly miss 10000. */
    assert(test_build_idle_replay(4000, 10000, 10000, 0, 0, 0) > 0);
    assert(test_clock_left == 0 && cur->walked);
    assert(test_replay_phase == 0.5 && s_costBuildLastNs == 5000);

    const unsigned walks = test_walk_calls;
    const uint64_t repeatClock[] = {10000};
    set_test_clock(repeatClock, 1);
    assert(test_build_idle_replay(9000, 14500, 10000, 0, 0, 0) > 0);
    assert(test_clock_left == 0 && test_walk_calls == walks);
    assert(test_replay_phase == 0.6 && s_costBuildLastNs == 1000);

    cur = demand_seal(3, 0, 4000);
    const uint64_t gridClock[] = {8000, 9000};
    set_test_clock(gridClock, 2);
    assert(test_build_idle_replay(7000, 15000, 10000, 1, 1, 3) > 0);
    assert(test_clock_left == 0 && test_replay_phase == 0.25);
    assert(s_costBuildLastNs == 2000);

    cur = demand_seal(4, 0, 5000);
    const long declines = s_declCount[FI_DECL_DEADLINE_BUILT];
    const uint64_t lateClock[] = {15000};
    set_test_clock(lateClock, 1);
    assert(test_build_idle_replay(13000, 14000, 10000, 0, 0, 0) == 0);
    assert(test_clock_left == 0 && cur->walked && cur->walkOk);
    assert(s_declCount[FI_DECL_DEADLINE_BUILT] == declines + 1);
    mp6_fi_savestate_reset();
    assert_demand_stats(MP6_FI_WALK_NONE, 0);
    puts("Deferred window lifecycle, replay bytes and timing passed");
}

static void immediate_order_cases(void)
{
    long long pose;
    double alpha;

    s_presentOrder.nativePending = 1;
    FiStream *stream = demand_seal(1, 0, 6000);
    const long long endpoint = (long long)stream->tick * 1000;
    assert(s_presentOrder.nativeInWindow && !s_presentOrder.nativePending);
    assert(s_presentOrder.lastQueued == endpoint);

    alpha = -0.94;
    assert(!fi_select_replay_pose(stream->tick, 1, 1, 1, 1, &alpha, endpoint, &pose));
    assert(fi_select_replay_pose(stream->tick, 0, 1, 1, 1, &alpha, endpoint, &pose));
    assert(pose < endpoint && alpha == -0.94); /* paced semantics unchanged */

    alpha = 0.4;
    assert(fi_select_replay_pose(536, 1, 0, 1, 1, &alpha, 536000, &pose));
    assert(pose == 536400);
    alpha = -0.9;
    assert(fi_select_replay_pose(537, 1, 1, 1, 1, &alpha, 536400, &pose));
    assert(pose == 536700 && alpha == -0.3); /* true delayed re-entry */
    alpha = -0.9;
    assert(!fi_select_replay_pose(537, 1, 1, 1, 0, &alpha, 536400, &pose));
    alpha = -0.6;
    assert(!fi_select_replay_pose(537, 1, 1, 1, 1, &alpha, 536400, &pose));
    alpha = 1.0;
    assert(!fi_select_replay_pose(537, 1, 0, 1, 1, &alpha, 537000, &pose));
    alpha = 0.0;
    assert(!fi_select_replay_pose(537, 1, 0, 0, 1, &alpha, 537000, &pose));
    assert(fi_select_replay_pose(537, 1, 1, 0, 1, &alpha, 536950, &pose));
    assert(pose == 537000);

    for (int delayed = 0; delayed <= 1; ++delayed) {
        long long last = (537 - delayed) * 1000;
        for (int phase = 1; phase < 1000; ++phase) {
            alpha = (phase + 0.25) / 1000.0 - delayed;
            assert(fi_select_replay_pose(537, 1, delayed, 1, phase == 1, &alpha, last, &pose));
            assert(pose > last && pose <= (538 - delayed) * 1000);
            last = pose;
            assert(!fi_select_replay_pose(537, 1, delayed, 1, phase == 1, &alpha, last, &pose));
        }
    }

    fi_capture_fail();
    assert(s_presentOrder.lastQueued == -1 && !s_presentOrder.nativeInWindow);
    s_presentOrder.nativePending = 1;
    s_presentOrder.lastQueued = 9999;
    mp6_fi_savestate_reset();
    assert(s_presentOrder.lastQueued == -1 && !s_presentOrder.nativeInWindow &&
           !s_presentOrder.nativePending);
    puts("Immediate replay chronology and capture reset passed");
}
#endif

#ifdef MP6_FI_PRESENT_WINDOW_TEST
/* Run the real scheduler and both replay builders, with only presentation
 * and time supplied by the fixture. */
static uint64_t test_present_work;
static uint64_t test_endpoint_work;
static uint64_t test_ready_wake;
static int test_smooth_mode = 1;
static int test_paced_mode;
static int test_fifo_surface, test_refresh_millihz;
static int test_replay_ready = 1;
static unsigned test_ready_checks;
static uint64_t test_last_ready_wait;
static bool test_frame_ready = true;
static unsigned test_frames;
static unsigned test_busy_after = UINT32_MAX;
static unsigned test_busy_retries;
static unsigned test_host_yields;
static unsigned test_hold_requests;
static float test_motion_scale;
static uint8_t test_present_bytes[1024];
static size_t test_present_size;
static struct TestPresentation {
    long long pose;
    float translation, normal, scale;
} test_presentations[64];
#ifdef MP6_AURORA_RETAINED_REPLAY
static unsigned test_retained_calls;
#endif

int mp6_launcher_cfg_smooth_frames(void) { return test_smooth_mode; }
int mp6_display_vsync_enabled(void) { return test_paced_mode; }
int mp6_surface_uses_fifo(void) { return test_fifo_surface; }
int mp6_display_info_get(Mp6DisplayInfo *out)
{
    out->refreshMilliHz = test_refresh_millihz;
    return test_refresh_millihz > 0;
}
int mp6_host_sleep_until_ns(uint64_t ns) { assert(ns >= test_present_now); test_present_now = ns; return 1; }
void mp6_host_sleep_ns(uint64_t ns)
{
    if (!ns) ++test_host_yields;
    test_present_now += ns ? ns : 10000;
}
void SDL_PumpEvents(void) {}
int aurora_wait_replay_ready(uint64_t maxWaitNs)
{
    ++test_ready_checks;
    test_last_ready_wait = maxWaitNs;
    if (test_ready_wake) test_present_now = test_ready_wake;
    if (test_frames == test_busy_after && test_busy_retries) {
        if (test_busy_retries != UINT32_MAX) --test_busy_retries;
        return 0;
    }
    return test_replay_ready;
}
int aurora_wait_replay_ready_keep(uint64_t maxWaitNs, int keep) { (void)keep; return aurora_wait_replay_ready(maxWaitNs); }
bool aurora_try_begin_frame(void) { test_present_size = 0; return test_frame_ready; }
void aurora_end_frame(void)
{
    assert(test_present_size);
    const FiStream *stream = &s_streams[s_latest];
    const float pose = rd_bef32(test_present_bytes + stream->posOff[0] + 12);
    const float endpoint = rd_bef32(stream->data + stream->posOff[0] + 12);
    test_present_now += pose == endpoint ? test_endpoint_work : test_present_work;
}
int aurora_hold_next_frame(void) { ++test_hold_requests; return 1; }
int mp6_launcher_menu_presenting(void) { return 0; }
int aurora_present_held_frame(int64_t atNs) { (void)atNs; abort(); }
int64_t aurora_present_latency_ns(void) { return 0; }
/* Which source the renderer was given for the frame being built. */
static const void *(*test_array_source)(const void *, uint32_t, void *);
/* Synthetic streams do not inherit array bindings from a GPU decoder. */
uint32_t aurora_gx_bound_arrays(const void **data, uint32_t *size, uint32_t max)
{
    (void)data;
    (void)size;
    (void)max;
    return 0;
}
void aurora_gx_set_array_source(const void *(*fn)(const void *, uint32_t, void *), void *user)
{
    (void)user;
    test_array_source = fn;
}
/* The renderer under this fixture never has frames waiting. */
static int test_frames_ahead;
void aurora_set_frames_ahead(int frames) { test_frames_ahead = frames; }
int64_t aurora_present_free_ns(void) { return 0; }
void aurora_gx_submit_raw(const void *bytes, uint32_t size)
{
    assert(test_present_size + size <= sizeof(test_present_bytes));
    memcpy(test_present_bytes + test_present_size, bytes, size);
    test_present_size += size;
}
#ifdef MP6_AURORA_RETAINED_REPLAY
int aurora_gx_replay_stream(const void *data, uint32_t size, int record)
{
    (void)record;
    ++test_retained_calls;
    aurora_gx_submit_raw(data, size);
    return 0;
}
void aurora_gx_replay_invalidate(void) {}
void aurora_gx_replay_stats(uint64_t *out) { memset(out, 0, 6 * sizeof(*out)); }
void aurora_gx_replay_set_verify(int on) { (void)on; }
void aurora_gx_replay_verify_stats(uint64_t *ok, uint64_t *fail) { *ok = *fail = 0; }
#endif
void mp6_ao_begin_frame(void) {}
/* A hidden tick contributes no AO. Every displayed fraction must visit the
 * coverage and depth markers in the sealed order, using that fraction's
 * matrix bytes. Without an active probe none of these markers is expected. */
static unsigned test_ao_mark, test_ao_poses;
static float test_ao_translation[3];
static void expect_effect(int camera, unsigned kind)
{
    static const unsigned order[] = {12, 6, 1, 2, 3, 4, 0, 5};
    assert(camera == 2 && test_ao_mark && test_ao_mark <= sizeof(order) / sizeof(order[0]));
    assert(order[test_ao_mark - 1] == kind);
    test_ao_mark = kind == 5 ? 1 : test_ao_mark + 1;
}
void mp6_ao_apply(const Mp6AoView *view)
{
    expect_effect(view->camera, 0);
    assert(test_ao_poses < 3 && test_present_size >= offsets[0] + 16);
    test_ao_translation[test_ao_poses++] = rd_bef32(test_present_bytes + offsets[0] + 12);
}
void mp6_ao_capture_decals(int camera, int after) { expect_effect(camera, after ? 2 : 1); }
void mp6_ao_capture_inherited(int camera) { expect_effect(camera, 6); }
void mp6_ao_camera_reset_recorded(int camera) { expect_effect(camera, 12); }
int mp6_ao_foliage_begin(int camera) { expect_effect(camera, 3); return 1; }
void mp6_ao_foliage_end(int camera) { expect_effect(camera, 4); }
void mp6_scene_post_begin_frame(void) {}
void mp6_effect_governor_tick(void) {}
int mp6_scene_post_active(void) { return 0; }
void mp6_scene_post_apply(const Mp6AoView *view, int first) { assert(!first); expect_effect(view->camera, 5); }
void mp6_scene_post_motion_scale(float scale) { test_motion_scale = scale; }
void mp6_launcher_frame_overlay(void) {}
void mp6_present_counters_add(long begins, long ends)
{
    assert(begins == 1 && ends == 1);
    assert(test_frames < sizeof(test_presentations) / sizeof(test_presentations[0]));
    test_presentations[test_frames++] = (struct TestPresentation){
        .pose = mp6_fi_shown_content_milli(1),
        .translation = rd_bef32(test_present_bytes + offsets[0] + 12),
        .normal = rd_bef32(test_present_bytes + offsets[0] + 48 + 5),
        .scale = test_motion_scale,
    };
}
void mp6_frame_dump_present(int replay) { assert(replay == 1); }
void mp6_fi_deformed_reset(void) { abort(); }
int mp6_rt_material_begin(int camera) { (void)camera; abort(); }
void mp6_rt_material_end(int camera) { (void)camera; abort(); }
int mp6_rt_material_from_target(int camera) { (void)camera; abort(); }
void mp6_rt_flush(void) {}
void mp6_rt_apply(const Mp6AoView *view, const Mp6RtSceneSnapshot *scene, int shadowRequired)
{ (void)view; (void)scene; (void)shadowRequired; abort(); }
void mp6_rt_recording_shadow_failure(int camera) { (void)camera; abort(); }
uint64_t aurora_frame_output_recovery_pending(void) { return 0; }
Mp6RtSceneSnapshot *mp6_rt_scene_alloc_pose(const Mp6RtSceneSnapshot *scene, Mp6RtWritableGeometry *geometry, int share_masks)
{
    (void)share_masks;
    (void)scene; (void)geometry; abort();
}
Mp6RtSceneSnapshot *mp6_rt_scene_clone(const Mp6RtSceneSnapshot *scene, Mp6RtWritableGeometry *geometry)
{
    (void)scene; (void)geometry; abort();
}
void mp6_rt_scene_copy_range(const Mp6RtSceneSnapshot *source, const Mp6RtWritableGeometry *geometry,
                            size_t begin, size_t end)
{
    (void)source; (void)geometry; (void)begin; (void)end; abort();
}

static const int64_t present_period = 16000000;

static FiStream *present_smooth_window_for_mode(int fifo)
{
    mp6_fi_savestate_reset();
    test_smooth_mode = 1;
    test_paced_mode = test_fifo_surface = fifo;
    test_refresh_millihz = fifo ? 239970 : 0;
    mp6_tick_count += 64;
    s_lastPeriodNs = present_period;
    test_replay_ready = 1;
    test_frame_ready = true;
    test_ready_wake = 0;
    test_busy_after = UINT32_MAX;
    test_busy_retries = 0;
    s_smoothWindow = s_smoothPending = s_smoothBackoff = s_smoothMissRun = 0;
    s_heldWindow = s_holdPending = s_gridLive = 0;
    s_queueReserveNs = 0;
    const unsigned holds = test_hold_requests;
    assert(!mp6_fi_tick_frame_hidden(mp6_fi_smooth_hide_tick(), 0));
    FiStream *first = demand_seal(1, 0, 84000000);
    assert(s_presentOrder.nativeInWindow && s_presentOrder.lastQueued == first->tick * 1000);

    /* Observe a usable deadline on a visible tick before the next hides. */
    const unsigned before = test_frames, ready_checks = test_ready_checks;
    test_present_now = 85000000;
    assert(mp6_fi_window_present((int64_t)test_present_now, present_period) == 0);
    assert(!s_presentOrder.roomForReplay && !mp6_fi_smooth_hide_tick());
    /* Time spent waiting to open the real frame is already in this clock. */
    s_queueReserveNs = present_period;
    test_replay_ready = 0;
    assert(mp6_fi_window_present(100000000, present_period) == 0);
    assert(!s_presentOrder.roomForReplay && !mp6_fi_smooth_hide_tick());
    assert(test_ready_checks == ready_checks + 1 && test_last_ready_wait == 0);
    test_replay_ready = 1;
    assert(mp6_fi_window_present(100000000, present_period) == 0);
    s_queueReserveNs = 0;
    assert(s_presentOrder.roomForReplay && test_frames == before);
    assert(test_ready_checks == ready_checks + 2 && test_last_ready_wait == 0);
    assert(mp6_fi_tick_frame_hidden(mp6_fi_smooth_hide_tick(), 0));
    assert(holds == test_hold_requests);
    FiStream *stream = demand_seal(2, 0, 100000000);
    assert(s_smoothWindow && !s_heldWindow && !s_presentOrder.nativeInWindow);
    assert(s_presentOrder.lastQueued == first->tick * 1000);
    assert(!s_presentOrder.roomForReplay);
    test_present_now = 101000000;
    return stream;
}

static FiStream *present_smooth_window(void)
{
    return present_smooth_window_for_mode(0);
}

static int64_t window_deadline(int64_t budget)
{
    return (int64_t)test_present_now + present_period / fi_margin_div() + budget;
}

static void set_replay_costs(int64_t fraction_cost)
{
    s_replayBudgetNs = fraction_cost;
    s_fractionBudgetNs = fraction_cost;
    s_endpointBudgetNs = 1000000;
}

static void assert_present_sequence(unsigned fractions, int64_t fraction_cost)
{
    FiStream *stream = present_smooth_window();
    const FiStream *previous = &s_streams[s_prev];
    const long long endpoint = (long long)stream->tick * 1000;
    const unsigned before = test_frames;
    set_replay_costs(fraction_cost);
    test_present_work = fraction_cost;
    test_endpoint_work = 0;
    int64_t budget = s_endpointBudgetNs + fractions * fraction_cost + 100000;
    if (fractions) budget -= s_endpointBudgetNs;
    const int64_t deadline = window_deadline(budget);
    long long pose = s_presentOrder.lastQueued;
    for (unsigned attempts = 0; attempts <= fractions && s_presentOrder.lastQueued < endpoint; ++attempts) {
        const int result = mp6_fi_window_present(deadline, present_period);
        assert(result == (s_presentOrder.finishEndpoint ? MP6_FI_ENDPOINT_PENDING : 1));
    }
    assert(test_frames == before + fractions + 1);
    for (unsigned i = 0; i < fractions; ++i) {
        const struct TestPresentation *sample = &test_presentations[before + i];
        assert(pose < sample->pose && sample->pose < endpoint);
        const double expected = 8.0 + 4.0 * (sample->pose - endpoint) / 1000.0;
        assert(fabs(sample->translation - expected) <= 0.0041);
        assert(sample->normal == 1.0f && sample->scale == 1.0f);
        pose = sample->pose;
    }
    const struct TestPresentation *last = &test_presentations[test_frames - 1];
    assert(last->pose == endpoint && last->scale == 1.0f);
    const uint32_t reference_size = fi_build_replay_reference(stream, previous, 0, 0.0);
    assert(test_present_size == reference_size && !memcmp(test_present_bytes, s_replayBuf, reference_size));
    assert(rd_bef32(test_present_bytes + offsets[0] + 12) == 8.0f);
    assert(rd_bef32(test_present_bytes + offsets[0] + 48 + 5) == 0.5f);
    assert(mp6_fi_window_present(deadline, present_period) == 0);
    assert(test_frames == before + fractions + 1);
}

static void animated_ao_case(void)
{
    FiStream *stream = present_smooth_window();
    const unsigned before = test_frames;
    static const unsigned kinds[] = {12, 6, 1, 2, 3, 4, 0, 5};
    for (unsigned i = 0; i < sizeof(kinds) / sizeof(kinds[0]); ++i) {
        const uint32_t offset = i < 3 ? 0 : i < 5 ? offsets[1] - 5 : stream->size;
        stream->ao[i] = (FiAoMarker){.offset = offset, .camera = 2, .kind = kinds[i], .view = {.camera = 2}};
    }
    stream->aoCount = sizeof(kinds) / sizeof(kinds[0]);
    test_ao_poses = 0;
    test_ao_mark = 1;
    set_replay_costs(4000000);
    test_present_work = 4000000;
    test_endpoint_work = 0;
    const int64_t deadline = window_deadline(2 * test_present_work + 100000);
    for (unsigned i = 0; i < 3; ++i) {
        assert(mp6_fi_window_present(deadline, present_period) > 0);
        assert(test_frames == before + i + 1 && test_ao_poses == i + 1 && test_ao_mark == 1);
        assert(test_ao_translation[i] == test_presentations[before + i].translation);
        if (i) assert(test_ao_translation[i] > test_ao_translation[i - 1]);
    }
    assert(test_ao_translation[2] == 8.0f);
    test_ao_mark = 0;
    puts("Hidden tick AO follows both fractions and the displayed endpoint");
}

static void committed_endpoint_case(void)
{
    const FiStream *stream = present_smooth_window();
    const long long endpoint = (long long)stream->tick * 1000;
    const unsigned before = test_frames;
    set_replay_costs(4000000);
    test_present_work = 4000000;
    test_endpoint_work = 1000000;
    const int64_t deadline = window_deadline(test_present_work + 100000);
    test_busy_after = before + 1;
    test_busy_retries = UINT32_MAX;
    assert(mp6_fi_window_present(deadline, present_period) == MP6_FI_ENDPOINT_PENDING);
    assert(test_frames == before + 1 && s_presentOrder.finishEndpoint);
    assert(s_presentOrder.lastQueued > endpoint - 1000 && s_presentOrder.lastQueued < endpoint);
    assert(mp6_fi_window_present(deadline, present_period) == -1);
    assert(test_frames == before + 1 && s_presentOrder.finishEndpoint);
    test_busy_after = UINT32_MAX;
    assert(mp6_fi_window_present(deadline, present_period) == 1);
    assert(test_frames == before + 2 && s_presentOrder.lastQueued == endpoint);
    assert(!s_presentOrder.finishEndpoint);
    assert(test_present_now > (uint64_t)deadline);
    assert(test_present_now - (uint64_t)deadline <= (uint64_t)present_period / 8);

    stream = present_smooth_window();
    const long long switched_endpoint = (long long)stream->tick * 1000;
    set_replay_costs(4000000);
    test_busy_after = test_frames + 1;
    test_busy_retries = UINT32_MAX;
    const int64_t switch_deadline = window_deadline(4100000);
    assert(mp6_fi_window_present(switch_deadline, present_period) == MP6_FI_ENDPOINT_PENDING);
    const unsigned frames_at_switch = test_frames, probes_at_switch = test_ready_checks;
    test_paced_mode = 1;
    assert(mp6_fi_window_present(switch_deadline, present_period) == 0);
    assert(test_frames == frames_at_switch && test_ready_checks == probes_at_switch);
    assert(s_presentOrder.finishEndpoint && s_presentOrder.lastQueued < switched_endpoint);
    test_smooth_mode = 0;
    test_paced_mode = 1;
    assert(!mp6_fi_tick_frame_hidden(mp6_fi_smooth_hide_tick(), 0));
    demand_seal(3, 0, 116000000);
    assert(!s_presentOrder.finishEndpoint && s_presentOrder.nativeInWindow);
    assert(s_presentOrder.lastQueued > switched_endpoint);

    present_smooth_window();
    set_replay_costs(4000000);
    test_busy_after = test_frames + 1;
    test_busy_retries = UINT32_MAX;
    assert(mp6_fi_window_present(window_deadline(4100000), present_period) == MP6_FI_ENDPOINT_PENDING);
    assert(s_presentOrder.finishEndpoint);
    mp6_fi_savestate_reset();
    assert(!s_presentOrder.finishEndpoint && s_presentOrder.lastQueued == -1);
    assert(mp6_fi_window_present(window_deadline(4100000), present_period) == 0);
    puts("Committed Immediate endpoint retry and bounded deadline carry passed");
}

static double g_tickHz = 60.0;
static int64_t g_tickPeriodNs, g_tickNextDeadline;
static int64_t g_tickSlackMinNs, g_tickSlackMaxNs, g_tickSlackSumNs, g_tickLastSlackNs;
static int64_t g_tickLateMaxNs, g_tickLateSumNs, g_tickLastLateNs;
static long g_tickSlackSamples, g_tickSlackStarved, g_tickLateSamples;

static void mp6_tick_throttle_init(void) { abort(); }
static int mp6_tick_quick_play_apply(void) { return 1; }
/* The fixture drives its own clock at normal speed. Keep the default
 * spin window and coarse sleep policy independent of the host settings. */
static void mp6_quick_vsync_pull(void) {}
static int mp6_tick_sleep_exact(void) { return 0; }
#define mp6_tick_spin_ms() MP6_TICK_SPIN_WINDOW_MS
static int64_t mp6_tick_clock_now(void) { return (int64_t)mp6_host_monotonic_ns(); }
static int mp6_decode_ahead_idle(int64_t until) { (void)until; return 0; }
#define YieldProcessor() mp6_host_sleep_ns(10000)
#include "throttle-under-test.inc"
#undef mp6_tick_spin_ms
#undef YieldProcessor

static void throttle_endpoint_case(void)
{
    const FiStream *stream = present_smooth_window();
    set_replay_costs(4000000);
    test_present_work = 4000000;
    test_endpoint_work = 1000000;
    const unsigned before = test_frames, yields = test_host_yields;
    const int64_t deadline = window_deadline(4100000);
    g_tickPeriodNs = present_period;
    g_tickNextDeadline = deadline - present_period;
    test_busy_after = before + 1;
    test_busy_retries = 1;
    assert(deadline - (int64_t)(test_present_now + test_present_work) < MP6_TICK_SPIN_WINDOW_MS * 1000000);
    mp6_tick_throttle_wait();
    assert(g_tickNextDeadline == deadline && test_host_yields == yields + 1);
    assert(test_frames == before + 2);
    assert(test_presentations[before].pose < stream->tick * 1000);
    assert(test_presentations[before + 1].pose == stream->tick * 1000);
    assert(g_tickLastLateNs > 0 && g_tickLastLateNs <= present_period / 8);
    mp6_fi_savestate_reset();
    puts("Immediate throttle retries the pending endpoint in the spin tail");
}

static void replay_debt_recovery_case(void)
{
    /* A cold window meets its original two-pose budget. The next window can
     * complete a third only with bounded endpoint credit. */
    present_smooth_window();
    set_replay_costs(3500000);
    s_endpointBudgetNs = test_endpoint_work = 3000000;
    test_present_work = 3500000;
    const int64_t runway = present_period / fi_margin_div() + 7600000;
    int64_t deadline = (int64_t)test_present_now + runway;
    g_tickPeriodNs = present_period;
    g_tickNextDeadline = deadline - present_period;
    const unsigned beginning = test_frames;
    mp6_tick_throttle_wait();
    assert(test_frames == beginning + 2 && s_presentOrder.endpointSettled);
    assert(g_tickLastLateNs == 0 && g_tickNextDeadline == deadline);

    assert(mp6_fi_tick_frame_hidden(mp6_fi_smooth_hide_tick(), 0));
    const FiStream *stream = demand_seal(3, 0, (uint64_t)deadline);
    assert(s_presentOrder.extraEndpointEligible && !s_presentOrder.extraEndpointReserved);
    test_present_now += present_period - runway;
    deadline += present_period;
    mp6_tick_throttle_wait();
    assert(test_frames == beginning + 5);
    assert(test_presentations[beginning + 3].pose - test_presentations[beginning + 2].pose >=
           FI_EXTRA_POSE_STEP_MILLI);
    assert(test_presentations[beginning + 4].pose == stream->tick * 1000);
    assert(test_presentations[beginning + 4].pose - test_presentations[beginning + 3].pose >=
           FI_EXTRA_POSE_STEP_MILLI);
    assert(g_tickLastLateNs > 0 && g_tickLastLateNs <= present_period / 8 + present_period / 16);
    assert(g_tickNextDeadline == deadline && !s_presentOrder.endpointSettled);

    assert(mp6_fi_tick_frame_hidden(mp6_fi_smooth_hide_tick(), 0));
    demand_seal(4, 0, test_present_now);
    assert(!s_presentOrder.extraEndpointEligible && !s_presentOrder.extraEndpointReserved);
    test_present_now += present_period - runway - 500000;
    deadline += present_period;
    mp6_tick_throttle_wait();
    assert(test_frames == beginning + 7 && !g_tickLastLateNs && g_tickNextDeadline == deadline);
    assert(s_presentOrder.endpointSettled);

    /* Being eligible for extra credit must not quantize fast, already funded
     * sessions. Offer a large native window with small replay costs. */
    assert(mp6_fi_tick_frame_hidden(mp6_fi_smooth_hide_tick(), 0));
    stream = demand_seal(5, 0, (uint64_t)deadline);
    assert(s_presentOrder.extraEndpointEligible);
    set_replay_costs(500000);
    test_present_work = 500000;
    test_endpoint_work = 0;
    const int64_t fast_deadline = window_deadline(7200000);
    const unsigned fast_start = test_frames;
    const long long endpoint = stream->tick * 1000;
    while (test_frames < fast_start + 22 && s_presentOrder.lastQueued < endpoint)
        assert(mp6_fi_window_present(fast_deadline, present_period) > 0);
    assert(s_presentOrder.lastQueued == endpoint && test_frames >= fast_start + 11);
    for (unsigned i = fast_start + 1; i + 1 < test_frames; ++i) {
        const long long step = test_presentations[i].pose - test_presentations[i - 1].pose;
        assert(step > 0 && step < FI_EXTRA_POSE_STEP_MILLI);
    }
    assert(!s_presentOrder.extraEndpointReserved && s_presentOrder.endpointSettled);

    /* Changing to paced mode retires Immediate budget state before the
     * next frame is sealed, and a capture reset clears its lifecycle state. */
    test_paced_mode = 1;
    assert(!mp6_fi_tick_frame_hidden(0, 0));
    assert(!s_presentOrder.extraEndpointEligible && !s_presentOrder.extraEndpointReserved &&
           !s_presentOrder.endpointSettled);
    demand_seal(6, 0, test_present_now);
    assert(s_presentOrder.windowMode == FI_VSYNC && s_presentOrder.nativeInWindow);
    test_paced_mode = 0;
    assert(!mp6_fi_tick_frame_hidden(0, 0));
    assert(!s_presentOrder.extraEndpointEligible && !s_presentOrder.endpointSettled);
    mp6_fi_savestate_reset();
    assert(!s_presentOrder.extraEndpointEligible && !s_presentOrder.extraEndpointReserved &&
           !s_presentOrder.endpointSettled && s_presentOrder.lastQueued == -1);
    puts("Immediate fractional debt recovery, mode switch and uncapped fast window passed");
}

static void readiness_pivot_case(void)
{
    const FiStream *stream = present_smooth_window();
    const unsigned before = test_frames;
    set_replay_costs(4000000);
    const int64_t deadline = window_deadline(8000000);
    test_ready_wake = deadline - (present_period / fi_margin_div() + 1500000);
    assert(mp6_fi_window_present(deadline, present_period) == 1);
    assert(test_frames == before + 1);
    assert(test_presentations[before].pose == stream->tick * 1000);
    assert(!s_presentOrder.finishEndpoint && test_presentations[before].normal == 0.5f);
    mp6_fi_savestate_reset();
    puts("Late renderer readiness pivots to the exact Immediate endpoint");
}

static void fifo_refresh_slot_case(void)
{
    const struct { int refresh, total, mode; } cases[] = {
        {59940, 600, FI_VSYNC}, {60000, 600, FI_VSYNC},
        {90000, 900, FI_SMOOTH_FIFO}, {119880, 1200, FI_SMOOTH_FIFO},
        {120000, 1200, FI_SMOOTH_FIFO}, {144000, 1440, FI_SMOOTH_FIFO},
        {165000, 1650, FI_SMOOTH_FIFO}, {179820, 1800, FI_SMOOTH_FIFO},
        {239760, 2400, FI_SMOOTH_FIFO}, {239970, 2400, FI_SMOOTH_FIFO},
        {360000, 3600, FI_SMOOTH_FIFO}, {1000000, 4800, FI_SMOOTH_FIFO},
    };
    const int64_t nativePeriodNs = 16666667;
    s_lastPeriodNs = nativePeriodNs;
    test_smooth_mode = test_fifo_surface = 1;
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); ++i) {
        test_refresh_millihz = cases[i].refresh;
        mp6_tick_count += 64;
        assert(fi_present_mode(1) == cases[i].mode);
        const uint32_t ratio = fi_fifo_slot_ratio(nativePeriodNs);
        int total = 0;
        for (uint64_t tick = 0; tick < 600; ++tick) {
            const int quota = fi_fifo_replay_budget(tick, ratio);
            assert(quota == fi_fifo_replay_budget(tick + FI_FIFO_SLOT_SCALE, ratio));
            assert(quota >= 0 && quota < MP6_FI_PACED_REPLAYS);
            total += 1 + quota;
        }
        assert(total == cases[i].total);
    }
    assert(fi_present_mode(1) == FI_SMOOTH_FIFO && fi_present_mode(0) == FI_SMOOTH_IMMEDIATE);
    test_fifo_surface = 0;
    assert(fi_present_mode(1) == FI_VSYNC);
    test_fifo_surface = 1;
    assert(fi_present_mode(1) == FI_SMOOTH_FIFO);
    assert(fi_fifo_fraction_phase(3000, 2000, 1, 0) == 0.5);
    assert(fi_fifo_fraction_phase(3000, 2500, 1, 0) == 0.75);
    assert(fi_fifo_fraction_phase(3000, 2500, 0, 0) == 1.0);
    test_fifo_surface = test_refresh_millihz = 0;
    mp6_tick_count += 64;
    assert(fi_present_mode(1) == FI_VSYNC);
    puts("Strict FIFO refresh quotas, phase ordering and live mode selection passed");
}

static void fifo_ordered_recovery_case(int blocked)
{
    FiStream *stream = present_smooth_window_for_mode(1);
    const unsigned frames = test_frames;
    const long long missed = stream->tick * 1000;
    assert(s_presentOrder.windowMode == FI_SMOOTH_FIFO);
    assert(mp6_fi_window_present((int64_t)test_present_now, present_period) == 0);
    assert(s_presentOrder.lastQueued < missed && test_frames == frames);
    assert(!mp6_fi_tick_frame_hidden(mp6_fi_smooth_hide_tick(), 0));
    unsigned i = 0;
    const long long initialNative = missed + 1000;
    for (;;) {
        stream = demand_seal(3 + i, 0, 116000000 + i * present_period);
        const long long native = initialNative + i * 1000;
        assert(s_presentOrder.nativeInWindow && s_presentOrder.lastQueued == native);
        test_present_now = 117000000 + i * present_period;
        test_replay_ready = !blocked || i > 0;
        assert(mp6_fi_window_present(132000000 + i * present_period, present_period) == 0);
        assert(s_presentOrder.roomForReplay == test_replay_ready);
        assert(test_frames == frames && s_presentOrder.lastQueued == native);
        const int hide = mp6_fi_smooth_hide_tick();
        assert(hide == test_replay_ready);
        assert(mp6_fi_tick_frame_hidden(hide, 0) == hide);
        if (hide) break;
        assert(++i == 1);
    }
    const long long native = s_presentOrder.lastQueued;
    stream = demand_seal(4 + i, 0, 132000000 + i * present_period);
    assert(s_smoothWindow && !s_presentOrder.nativeInWindow);
    set_replay_costs(1000000);
    test_present_work = test_endpoint_work = 1000000;
    test_present_now = 133000000 + i * present_period;
    const int64_t deadline = window_deadline(12000000);
    const long long endpoint = (long long)stream->tick * 1000;
    for (unsigned attempt = 0; attempt < 4 && s_presentOrder.lastQueued < endpoint; ++attempt)
        assert(mp6_fi_window_present(deadline, present_period) > 0);
    assert(s_presentOrder.lastQueued == endpoint);
    long long previous = native;
    for (unsigned k = frames; k < test_frames; ++k) {
        assert(test_presentations[k].pose > previous);
        previous = test_presentations[k].pose;
    }
    printf("FIFO %s recovery used %u visible native endpoints; replay resumed in order\n",
           blocked ? "blocked" : "ready", i + 1);
    mp6_fi_savestate_reset();
    test_paced_mode = test_fifo_surface = test_refresh_millihz = 0;
    mp6_tick_count += 64;
}

static void fifo_recurring_hidden_miss_case(void)
{
    FiStream *stream = present_smooth_window_for_mode(1);
    const unsigned frames = test_frames;
    long long previous = s_presentOrder.lastQueued;
    unsigned visible = 0, initial_visible = 0;
    for (unsigned i = 0; i < 29; ++i) {
        test_present_now = 101000000 + i * present_period;
        const int native = s_presentOrder.nativeInWindow;
        /* Every real frame probes ready. Every hidden replay window runs
         * out of time before it can submit any pose. */
        const int64_t deadline = (int64_t)test_present_now + (native ? 14000000 : 0);
        assert(mp6_fi_window_present(deadline, present_period) == 0);
        assert(test_frames == frames);
        if (native) {
            assert(s_presentOrder.roomForReplay && s_presentOrder.lastQueued > previous);
            previous = s_presentOrder.lastQueued;
            ++visible;
            if (i < 18) ++initial_visible;
        } else {
            assert(i == 0 || (i >= 2 && (i - 2) % 9 == 0));
            assert(s_presentOrder.lastQueued == previous);
        }
        const int hide = mp6_fi_smooth_hide_tick();
        assert(mp6_fi_tick_frame_hidden(hide, 0) == hide);
        stream = demand_seal(3 + i, 0, 116000000 + i * present_period);
        assert(s_presentOrder.nativeInWindow == !hide && stream->tick == 3 + i);
    }
    assert(initial_visible == 15 && visible == 25);
    assert(s_presentOrder.retriedEmptyWindow && s_smoothWindow);
    set_replay_costs(1000000);
    test_present_work = test_endpoint_work = 1000000;
    test_present_now = 101000000 + 29 * present_period;
    const int64_t deadline = window_deadline(12000000);
    const long long endpoint = (long long)stream->tick * 1000;
    for (unsigned attempt = 0; attempt < 4 && s_presentOrder.lastQueued < endpoint; ++attempt)
        assert(mp6_fi_window_present(deadline, present_period) > 0);
    assert(s_presentOrder.lastQueued == endpoint);
    (void)mp6_fi_smooth_hide_tick();
    assert(!s_presentOrder.retriedEmptyWindow);
    puts("FIFO recurring misses allowed 15/18 visible native endpoints and returned to 8 per 9");
    puts("A complete hidden replay restored eligibility for one fast retry");
    mp6_fi_savestate_reset();
    test_paced_mode = test_fifo_surface = test_refresh_millihz = 0;
    mp6_tick_count += 64;
}

static void endpoint_template_case(void)
{
    FiStream *cur = present_smooth_window();
    const FiStream *prev = &s_streams[s_prev];
    fi_prepare_window();
    assert(cur->walkOk && cur->posCount == 2);
    cur->aoCount = 1;
    cur->ao[0] = (FiAoMarker){.offset = cur->posOff[1] - 5, .kind = 5, .camera = 2};
    cur->posKey[1].materialSource = 1;
    cur->rtMaterialAliases = 1;
    fi_walk_stream(cur);
    assert(cur->walkOk);
    fi_prepare_window();

    const uint32_t bytes = fi_build_replay(cur, prev, 0, 0.0);
    uint8_t exact[1024];
    assert(bytes && bytes <= sizeof(exact) && s_replayAoCount == 1);
    memcpy(exact, s_replayBuf, bytes);
    const FiAoMarker exact_marker = s_replayAo[0];
    assert(rd_bef32(exact + cur->posOff[1] + 12) == 8.0f);
    assert(rd_bef32(exact + cur->posOff[1] + 48 + 5) == 0.5f);
    for (unsigned pass = 0; pass < 2; ++pass) {
        const double alpha = -0.75 + 0.25 * pass;
        assert(fi_build_replay(cur, prev, 1, alpha) == bytes);
        fi_tex_rewrite(cur, prev, alpha);
    }
    assert(s_replayBufOwner == FI_REPLAY_BUF_PLAN && s_replayPlan.valid);
    assert(memcmp(s_replayBuf, exact, bytes));
    uint8_t *template = s_replayPlan.templateData;
    assert(fi_build_replay_endpoint(cur, prev) == bytes);
    assert(s_replayBuf == template && !s_replayPlan.valid);
    assert(!memcmp(s_replayBuf, exact, bytes));
    assert(s_replayAoCount == 1 && !memcmp(&s_replayAo[0], &exact_marker, sizeof(exact_marker)));
    mp6_fi_savestate_reset();
    puts("Exact endpoint replay template and material alias parity passed");
}

static void immediate_smooth_window_cases(void)
{
    test_present_clock_active = 1;
    assert_present_sequence(0, 4000000);
    assert_present_sequence(1, 4000000);
    assert_present_sequence(8, 1000000);
    FiStream *stream = present_smooth_window();
    const long long previous = s_presentOrder.lastQueued;
    const unsigned frames = test_frames;
    set_replay_costs(4000000);

    const int64_t deadline = window_deadline(2000000);
    test_replay_ready = 0;
    assert(mp6_fi_window_present(deadline, present_period) == -1);
    assert(s_presentOrder.lastQueued == previous && test_frames == frames);
    test_replay_ready = 1;
    test_frame_ready = false;
    assert(mp6_fi_window_present(deadline, present_period) == -1);
    assert(s_presentOrder.lastQueued == previous && test_frames == frames);
    assert(s_endpointBudgetNs == 1000000);
    test_frame_ready = true;
    assert(mp6_fi_window_present(deadline, present_period) == 1);
    assert(s_presentOrder.lastQueued == stream->tick * 1000);
    assert(test_frames == frames + 1);

    stream = present_smooth_window();
    set_replay_costs(4000000);
    const long long missed = stream->tick * 1000;
    assert(mp6_fi_window_present((int64_t)test_present_now, present_period) == 0);
    assert(s_presentOrder.lastQueued < missed && test_frames == frames + 1);
    /* The first tick after a complete Immediate miss is native recovery. */
    assert(!mp6_fi_tick_frame_hidden(mp6_fi_smooth_hide_tick(), 0));
    stream = demand_seal(3, 0, 116000000);
    assert(s_presentOrder.nativeInWindow && s_presentOrder.lastQueued == stream->tick * 1000);
    assert(s_presentOrder.lastQueued > missed);
    /* This native fallback has a real previous stream. A generous window may
     * re-arm delay, but must not send an extrapolated pose after real N. */
    const unsigned ready_checks = test_ready_checks;
    test_present_now = 117000000;
    assert(mp6_fi_window_present(132000000, present_period) == 0);
    assert(test_ready_checks == ready_checks + 1 && test_last_ready_wait == 0);
    assert(test_frames == frames + 1 && s_presentOrder.lastQueued == stream->tick * 1000);
    assert(s_presentOrder.roomForReplay && mp6_fi_smooth_hide_tick());

    test_smooth_mode = 0;
    assert(!mp6_fi_tick_frame_hidden(mp6_fi_smooth_hide_tick(), 0));
    stream = demand_seal(4, 0, 132000000);
    assert(s_presentOrder.nativeInWindow && s_presentOrder.lastQueued == stream->tick * 1000);
    assert(test_motion_scale == 1.0f && !s_heldWindow);
    present_smooth_window();
    set_replay_costs(4000000);
    const int64_t stale_deadline = window_deadline(6000000);
    test_ready_wake = stale_deadline + 1;
    assert(mp6_fi_window_present(stale_deadline, present_period) == 0);
    assert(s_presentOrder.lastQueued == 1000 && test_frames == frames + 1);
    mp6_fi_savestate_reset();
    assert(s_endpointBudgetNs == 0 && s_presentOrder.lastQueued == -1);
    assert(s_fractionBudgetNs == 0);
    assert(!s_presentOrder.roomForReplay);
    assert(mp6_fi_window_present(window_deadline(2000000), present_period) == 0);
    assert(test_frames == frames + 1);
#ifdef MP6_AURORA_RETAINED_REPLAY
    assert(test_retained_calls == test_frames);
#endif
    puts("Immediate Smooth replay scheduling and sealed endpoint bytes passed");
    endpoint_template_case();
    committed_endpoint_case();
    throttle_endpoint_case();
    readiness_pivot_case();
    replay_debt_recovery_case();
    fifo_refresh_slot_case();
    fifo_ordered_recovery_case(0);
    fifo_ordered_recovery_case(1);
    fifo_recurring_hidden_miss_case();
    animated_ao_case();
    test_present_clock_active = 0;
}


#endif

int main(void) {
    s_diag=0;
    mirrored_pair_oracle();
    malformed_lengths();
    walker_oracle_cases();
#ifdef MP6_BENCHMARK_WALK
    walker_benchmark();
#endif
    for (unsigned trial=0;trial<40;++trial) {
        used=positions=markerCount=0;
        mark(0);
        for (unsigned n=0;n<80;++n) {
            for(unsigned k=0;k<(n*13+trial)%91;++k) {
                current[used++]=GX_NOP;
                if(n%10==0 && k==3)mark(1);
                if(n%10==0 && k==8)mark(2);
            }
            matrix(n%10,n%8);
            if (n%9==0) { aurora(GX2_SET_FOREGROUND_CAPTURE,0); put32(n+1); }
            vertices(n);
            if (n%9==0) {
                aurora(GX2_SET_FOREGROUND_CAPTURE,4);
                aurora(GX2_MARK_FOREGROUND_CAPTURE,0); put32(n+1); current[used++]=1;
                aurora(GX2_REPLAY_FOREGROUND_CAPTURE,0); put32(n+1);
            }
            if(n%9==0) { current[used++]=0x61;put32(0x52000000u|((n&1)?1u<<11:0)); }
            if(n%7==0) { aurora(GX_AURORA_BEGIN_OFFSCREEN,8);mark(0);matrix(n%10,1);aurora(GX_AURORA_END_OFFSCREEN,0); }
            if(n%5==0) aurora(GX_AURORA_LOAD_COPY_DEST,8);
            if(n%11==0) aurora(GX_AURORA_DESTROY_TEXOBJ,4);
            if(n%13==0) aurora(GX_AURORA_REQUEST_DEPTH_SNAPSHOT,0);
        }
        for(unsigned i=0;i<20;++i) current[used++]=GX_NOP;
        mark(0);
        assert(used<sizeof(current) && positions<256);
        memcpy(previous,current,used);
        for(unsigned n=0;n<positions;++n) {
            unsigned variant=n%8;
            if(variant==1 || variant==4) wr_bef32(previous+offsets[n]+12,variant==4 ? -100.f : -1.f);
            if(variant==7) wr_bef32(previous+offsets[n],.9f);
            if(trial%2) varied_pair(n,trial);
        }
        FiStream cur={0},prev={0};
        cur.data=current;cur.size=used;cur.posCount=positions;cur.posOff=offsets;cur.posKey=keys;cur.prevPos=pairs;
        prev=cur;prev.data=previous;
        cur.aoCount=markerCount;memcpy(cur.ao,markers,markerCount*sizeof(*markers));
        cur.keyCount=positions;cur.posCap=256;
        prev.keyCount=positions;prev.walkOk=1;
        fi_walk_stream(&cur);
        assert(cur.walkOk && cur.commandCount<used/4);
        for(int interp=0;interp<2;++interp) for(unsigned step=0;step<5;++step) {
            double alpha=step*.25;
            unsigned prepared=test_prepare_calls;
            compare_replay(&cur,&prev,interp,alpha);
            if(interp)assert(s_dbgRewritten>0);
            if(!interp || (step>0 && positions<=FI_PAIR_CACHE_MAX))
                assert(test_prepare_calls==prepared);
        }
        if (trial == 0) {
#ifdef MP6_FI_REPLAY_TEST
            plan_fastpath_oracle(&cur, &prev);
#ifdef MP6_FI_REPLAY_PLAN_RETAINED_CAPACITY
            plan_capacity_lifecycle_oracle(&cur, &prev);
#endif
#endif
            uint32_t builds, hits;
            /* Freeze both endpoints to make the safe static candidate. Both
             * interpolation modes must reuse the same command/marker image,
             * while switching modes retires the entry. */
            memcpy(previous, current, used);
            for (unsigned n = 0; n < positions; ++n) keys[n].camera = 0;
            prev.data = previous;
            assert_replay_memo_hit(&cur, &prev, 0, .00, .73);
            assert_replay_memo_hit(&cur, &prev, 1, .00, .91);
            builds = s_replayMemoBuilds;
            hits = s_replayMemoHits;
            assert(fi_build_replay(&cur, &prev, 0, .25) > 0);
            assert(s_replayMemoBuilds == builds + 1 && s_replayMemoHits == hits);

            /* A camera cut is not a static-safe hit even when its endpoint
             * bytes are equal; the hit path rechecks the bounded camera mask. */
            fi_pair_cache_invalidate();
            assert(fi_build_replay(&cur, &prev, 1, .10) > 0);
            builds = s_replayMemoBuilds;
            hits = s_replayMemoHits;
            camera_cut = 1;
            assert(fi_build_replay(&cur, &prev, 1, .20) > 0);
            assert(s_replayMemoBuilds == builds + 1 && s_replayMemoHits == hits);
            assert(!s_replayMemo.valid);
            camera_cut = 0;

#ifdef MP6_FI_REPLAY_TEST
            plan_camera_memo_transition_oracle(&cur, &prev);
#endif

            /* Pair-cache allocation failure remains an exact fallback, and
             * equal endpoints are still safe to memoize without that scratch. */
            fi_pair_cache_invalidate();
            test_cache_grow_fail = 1;
            assert(fi_build_replay(&cur, &prev, 1, .30) > 0);
            assert(s_replayMemo.valid);
            builds = s_replayMemoBuilds;
            hits = s_replayMemoHits;
            test_cache_grow_fail = 0;
            assert(fi_build_replay(&cur, &prev, 1, .40) > 0);
            assert(s_replayMemoBuilds == builds && s_replayMemoHits == hits + 1);
#ifdef MP6_BENCHMARK_MEMO
            memo_component_benchmark(&cur, &prev);
#endif
            /* A failed walk cannot hit the previous static image, even when
             * the stream storage and stream object are reused afterward. */
            current[used - 1] = 0xff;
            fi_walk_stream(&cur);
            assert(fi_build_replay(&cur, &prev, 1, .50) == 0);
            assert(!s_replayMemo.valid);
            current[used - 1] = GX_NOP;
            fi_walk_stream(&cur);
            assert(cur.walkOk);
            for (unsigned n = 0; n < positions; ++n)
                keys[n].camera = (n % 8u == 6u) ? 1 : 0;
        }
        if (trial & 1u) {
            /* At least one moving/gated/invalid pair is present in every odd
             * trial; zero rewrites alone must never admit a memo entry. */
            assert_replay_memo_miss(&cur, &prev, 1, .11);
        }
        /* Allocation failure is exact fallback, never a dropped rewrite. */
        fi_pair_cache_invalidate();test_cache_grow_fail=1;
        compare_replay(&cur,&prev,1,.37);assert(!s_pairCacheCount);
        test_cache_grow_fail=0;compare_replay(&cur,&prev,1,.37);
        /* A camera cut is still consulted after endpoints have been cached. */
        camera_cut=1;compare_replay(&cur,&prev,1,.7);camera_cut=0;
        /* Re-walking or re-pairing the same storage must retire old endpoints. */
        varied_pair(1,trial+200);
        fi_walk_stream(&cur);compare_replay(&cur,&prev,1,.61);
        cur.prevPos=NULL;cur.prevPosCap=0;
        fi_pair_stream(&cur,&prev);compare_replay(&cur,&prev,1,.43);
        free(cur.prevPos);cur.prevPos=pairs;
        FiStream alternate=prev;alternate.data=current;
        compare_replay(&cur,&alternate,1,.5);
        compare_replay(&cur,&prev,1,.5);
        if(trial==0) {
            s_diag=3;compare_replay(&cur,&prev,1,.35);s_diag=0;
        }
        FiCmd *commands=cur.commands;
        uint32_t capacity=cur.commandCap;
        cur.ao[0].offset=offsets[0]+1; /* inside an XF command, not a boundary */
        fi_walk_stream(&cur);
        assert(!cur.walkOk && fi_build_replay(&cur,&prev,1,.5)==0);
        cur.ao[0]=markers[0];
        fi_walk_stream(&cur);
        assert(cur.walkOk && cur.commands==commands && cur.commandCap==capacity);
        current[used-1]=0xff; /* malformed tail must still fail closed */
        fi_walk_stream(&cur);
        assert(fi_build_replay(&cur,&prev,1,.5)==0);
#ifdef MP6_BENCHMARK
        current[used-1]=GX_NOP;
        fi_walk_stream(&cur);
        fi_pair_cache_invalidate();
        fi_build_replay(&cur,&prev,1,.5);
        double costs[2];
        for (unsigned order=0;order<2;++order) {
            unsigned candidate=(order+trial)%2;
            clock_t begin=clock();
            for (unsigned n=0;n<200;++n) {
                uint32_t bytes=candidate ? fi_build_replay(&cur,&prev,1,.5) :
                                          fi_build_replay_reference(&cur,&prev,1,.5);
                assert(bytes>0);
            }
            costs[candidate]=(double)(clock()-begin)*1000000./CLOCKS_PER_SEC/200.;
        }
        printf("REPLAY trial=%u reference_us=%.3f candidate_us=%.3f\n",trial,costs[0],costs[1]);
#ifdef MP6_BENCHMARK_ENDPOINTS
        for(unsigned windowReplays=1;windowReplays<=8;windowReplays*=2) {
            for(unsigned order=0;order<2;++order) {
                unsigned candidate=(order+trial)%2;
                clock_t begin=clock();
                for(unsigned window=0;window<2000;++window) {
                    fi_pair_cache_invalidate();
                    for(unsigned r=0;r<windowReplays;++r) {
                        uint32_t bytes=candidate ? fi_build_replay(&cur,&prev,1,(r+.5)/windowReplays) :
                                                  fi_build_replay_reference(&cur,&prev,1,(r+.5)/windowReplays);
                        assert(bytes>0);
                    }
                }
                costs[candidate]=(double)(clock()-begin)*1000000./CLOCKS_PER_SEC/2000./windowReplays;
            }
            printf("WINDOW trial=%u replays=%u reference_us=%.3f candidate_us=%.3f\n",
                   trial,windowReplays,costs[0],costs[1]);
        }
#endif
#endif
        free(cur.commands);
    }
    assert(s_pairCache && s_pairState);
    mp6_fi_savestate_reset();
    assert(!s_pairCache && !s_pairState && !s_pairCacheCur && !s_pairCachePrev);
    assert(!s_pairCacheCount && !s_pairCacheCap && !s_pairStateCap && model_resets==1);
    assert(!s_replayMemo.valid && !s_replayBuf && !s_replayCap);
#ifdef MP6_FI_REPLAY_TEST
    /* Savestate reset is the lifecycle release point, including when normal
     * pair invalidation retains bounded plan capacity. */
    assert(!s_replayPlan.valid && !s_replayPlan.actions &&
           !s_replayPlan.templateData && !s_replayPlan.actionCap &&
           !s_replayPlan.templateCap);
    assert(s_replayBufOwner == FI_REPLAY_BUF_NONE);
#endif
    puts("400 exact replay byte/marker comparisons passed");
#ifdef MP6_FI_DEMAND_WINDOW_TEST
    demand_window_cases();
    immediate_order_cases();
#ifdef MP6_FI_PRESENT_WINDOW_TEST
    immediate_smooth_window_cases();
#endif
#endif
    return 0;
}
