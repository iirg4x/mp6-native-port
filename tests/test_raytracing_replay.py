"""Exercise the CPU ray-scene pose against the raster replay builder."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from tools import build
from tests.test_frame_replay_batch import replay_test_source


ROOT = Path(__file__).resolve().parents[1]


@unittest.skipUnless(sys.platform == 'win32', 'Windows ray-scene replay')
class RayTracingReplay(unittest.TestCase):
    def test_pose_uses_rewritten_gx_matrices_and_deformation(self):
        fixture = r'''
#define main frame_replay_batch_main
#include "frame_replay_batch_selftest.c"
#undef main
#ifndef MP6_FI_PRESENT_WINDOW_TEST
void mp6_effect_governor_tick(void) {}
#endif

enum { LARGE_CASTERS = 70, TRIS_PER_CASTER = 512, LARGE_TRIS = LARGE_CASTERS * TRIS_PER_CASTER };
static Mp6RtSceneSnapshot copy;
static Mp6RtTriangle output[LARGE_TRIS];
static Mp6RtReceiver receiver_output[LARGE_TRIS];
static Mp6RtMaskedTriangle masked_output[LARGE_TRIS];
static unsigned retained;

void mp6_rt_scene_retain(const Mp6RtSceneSnapshot *s) { assert(s); ++retained; }
Mp6RtSceneSnapshot *mp6_rt_scene_alloc_pose(const Mp6RtSceneSnapshot *s, Mp6RtWritableGeometry *geometry, int share_masks)
{
    assert(s->triangle_count <= LARGE_TRIS);
    copy = *s;
    memset(output, 0xff, s->triangle_count * sizeof(*output));
    memset(receiver_output, 0xff, s->triangle_count * sizeof(*receiver_output));
    memset(masked_output, 0xff, s->triangle_count * sizeof(*masked_output));
    copy.triangles = output;
    copy.receivers = receiver_output;
    if (!share_masks) copy.masked_triangles = masked_output;
    *geometry = (Mp6RtWritableGeometry){output, receiver_output, share_masks ? NULL : masked_output};
    return &copy;
}

void mp6_rt_scene_copy_range(const Mp6RtSceneSnapshot *s, const Mp6RtWritableGeometry *geometry,
                             size_t begin, size_t end)
{
    assert(begin <= end && end <= s->triangle_count);
    const size_t count = end - begin;
    if (geometry->triangles)
        memcpy(geometry->triangles + begin, s->triangles + begin, count * sizeof(*output));
    memcpy(geometry->receivers + begin, s->receivers + begin, count * sizeof(*receiver_output));
    if (geometry->masked_triangles)
        memcpy(geometry->masked_triangles + begin, s->masked_triangles + begin, count * sizeof(*masked_output));
}

Mp6RtSceneSnapshot *mp6_rt_scene_clone(const Mp6RtSceneSnapshot *s, Mp6RtWritableGeometry *geometry)
{
    Mp6RtSceneSnapshot *result = mp6_rt_scene_alloc_pose(s, geometry, 0);
    mp6_rt_scene_copy_range(s, geometry, 0, s->triangle_count);
    return result;
}

static void bind_matrix(unsigned index, int model, const FiMtx *pose)
{
    fi_write_mtx(current + offsets[index], pose);
    assert(fi_write_nrm_from_pos(current + offsets[index] + 53, pose));
    keys[index] = (FiPosKey){.model = model, .camera = 0, .valid = 1,
                             .generation = 17, .sub = 0x4000};
}

static void texture_matrix(float scroll)
{
    current[used++] = GX_LOAD_XF_REG;
    put32((7u << 16) | 0x78u);
    const float matrix[8] = {-1, 0, .5f, scroll, 0, 1, 0, 0};
    for (unsigned i = 0; i < 8; ++i) {
        wr_bef32(current + used, matrix[i]);
        used += 4;
    }
}

int main(void)
{
    s_diag = 0;
    const FiMtx identity = {{{1,0,0,0},{0,1,0,0},{0,0,1,-100}}};
    const double angle = 0.1396263401595464; /* eight degrees, within FI's rotation gate */
    FiMtx rod_before = {{{-1.75*cos(angle),-sin(angle),0,8},
                         {-1.75*sin(angle),cos(angle),0,0},{0,0,1,-100}}};
    FiMtx rod_after = {{{-2,0,0,10},{0,1,0,0},{0,0,1,-100}}};
    FiMtx body_after = identity;
    body_after.m[0][3] = 80; /* translation snap, should still blend its local vertices */

    matrix(0, 0); bind_matrix(0, 8, &rod_before);
    texture_matrix(-.02f);
    matrix(0, 0); bind_matrix(1, 9, &identity);
    texture_matrix(.04f);
    memcpy(previous, current, used);
    FiPosKey previous_keys[2];
    memcpy(previous_keys, keys, sizeof(previous_keys));
    FiStream prev = {.data = previous, .size = used, .keyCount = 2,
                     .posKey = previous_keys, .tick = 1, .sealed = 1};

    used = positions = 0;
    aurora(GX_AURORA_BEGIN_OFFSCREEN, 8);
    matrix(0, 0); bind_matrix(0, 10, &identity);
    aurora(GX_AURORA_END_OFFSCREEN, 0);
    matrix(0, 0); bind_matrix(1, 9, &body_after);
    matrix(0, 0); bind_matrix(2, 8, &rod_after);
    texture_matrix(.01f);
    matrix(0, 0); bind_matrix(3, 8, &rod_after);
    texture_matrix(.01f);
    keys[3].sub = 0x2000; /* The material copy has no corresponding load in N-1. */
    s_streams[0].keyCount = 4;
    s_streams[0].posKey = keys;
    s_cur = 0;
    s_replayAllowed = 0;
    s_ftTick = 0;
    assert(!mp6_fi_rt_pose_needed());
    s_ftTick = 1;
    assert(mp6_fi_rt_pose_needed());
    s_ftTick = 0;
    s_replayAllowed = 1;
    assert(mp6_fi_rt_pose_needed());
    const float tracked[2][4] = {{-1, 0, .5f, .01f}, {0, 1, 0, 0}};
    float actual[2][4];
    uint32_t ordinal;
    mp6_fi_rt_note_texture_select(GX_IDENTITY, 1);
    assert(mp6_fi_rt_texture_transform(actual, &ordinal) && ordinal == UINT32_MAX);
    assert(actual[0][0] == 1 && actual[1][1] == 1);
    mp6_fi_rt_note_texture_select(GX_TEXMTX0, 0);
    assert(!mp6_fi_rt_texture_transform(actual, &ordinal));
    mp6_fi_rt_note_texture_select(GX_TEXMTX0, 1);
    assert(!mp6_fi_rt_texture_transform(actual, &ordinal));
    mp6_fi_rt_note_texture_load(tracked, GX_TEXMTX0, 1);
    assert(mp6_fi_rt_texture_transform(actual, &ordinal) && ordinal == 0);
    assert(memcmp(actual, tracked, sizeof(tracked)) == 0);
    const uint32_t watermark = mp6_fi_rt_texture_watermark();
    mp6_fi_rt_material_texture_source(0, watermark); /* No new private load yet. */
    assert(s_streams[0].rtTextureAliasCount == 0);
    mp6_fi_rt_note_texture_load(tracked, GX_TEXMTX0, 1);
    mp6_fi_rt_material_texture_source(0, watermark);
    mp6_fi_rt_material_source(2);
    s_cur = -1;
    FiStream cur = {.data = current, .size = used, .keyCount = 4,
                    .posKey = keys, .tick = 2, .sealed = 1, .rtCount = 1,
                    .rtMaterialAliases = s_streams[0].rtMaterialAliases,
                    .rtTextureCount = s_streams[0].rtTextureCount,
                    .rtTextureAliases = s_streams[0].rtTextureAliases,
                    .rtTextureAliasCount = s_streams[0].rtTextureAliasCount};
    s_streams[0].posKey = NULL;
    fi_walk_stream(&prev);
    fi_walk_stream(&cur);
    assert(cur.walkOk && prev.walkOk);
    fi_pair_stream(&cur, &prev);
    fi_tex_pair(&cur, &prev);
    assert(cur.prevPos[0] == -1 && cur.prevPos[1] == 1 && cur.prevPos[2] == 0 && cur.prevPos[3] == -1);
    assert(s_texPairCount == 2 && cur.rtTextureAliasCount == 1);
    /* The load counts still match when the second matrix moves to a different GX bank. */
    const uint32_t second = prev.texCommands[1];
    prev.commands[second].xfAddr += 12;
    fi_tex_pair(&cur, &prev);
    assert(s_texPairCount == 0);
    fi_walk_stream(&prev);
    fi_tex_pair(&cur, &prev);
    assert(s_texPairCount == 2 && prev.texCount == 2);

    Mp6RtTriangle real[3] = {{{{-1590, 0, -100}}}, {{{85, 0, -100}}}, {{{5, 0, -100}}}};
    Mp6RtReceiver receivers[3] = {{.normal = {{-.447214f, .894427f, 0}}, .lightMask = 4}};
    Mp6RtReplayTriangle local[3] = {{.position = {{800, 0, 0}},
                                    .normal = {{1,1,0}, {1,1,0}, {1,1,0}},
                                    .uv = {{.2f, .4f}}},
                                   {.position = {{5, 0, 0}}, .position_index = {1,1,1}},
                                   {.position = {{5, 0, 0}}}};
    /* Addresses are pure identities here. Dereferencing them in the ray
       pose would crash. The authoritative data is in the same arenas GX uses. */
    FiDefBuf deformed[] = {{.data = (float *)0x1000, .floats = 6, .offset = 0, .prevOffset = 0},
                          {.data = (float *)0x2000, .floats = 3, .offset = 6, .prevOffset = 6}};
    uint32_t moving[] = {0, 1};
    float new_arena[] = {0,0,0, 5,0,0, 1,1,0};
    float old_arena[] = {0,0,0, 3,0,0, 1,3,0};
    s_defLatest = 0;
    s_defPrev = 1;
    s_defBlended = 2;
    s_def[0] = (FiDefSet){.bufs = deformed, .arena = new_arena, .moving = moving, .movingCount = 2};
    s_def[1] = (FiDefSet){.arena = old_arena};

    Mp6RtCaster casters[3] = {{.first_triangle = 0, .triangle_count = 1, .replay_position = 2,
                               .normal_array = 0x2000, .replay_texture = 0},
                              {.first_triangle = 1, .triangle_count = 1, .replay_position = 1,
                               .position_array = 0x1000, .replay_texture = UINT32_MAX},
                              {.first_triangle = 2, .triangle_count = 1, .replay_position = 0,
                               .replay_texture = UINT32_MAX}};
    Mp6RtMaskedTriangle masks[3] = {{.maskIndex = 1, .uv = {{.31f, .4f}}},
                                    {.maskIndex = MP6_RT_OPAQUE_MASK}, {.maskIndex = MP6_RT_OPAQUE_MASK}};
    Mp6RtSceneSnapshot scene = {.triangles = real, .receivers = receivers, .replay_triangles = local,
                                .triangle_count = 3, .casters = casters, .caster_count = 3,
                                .masked_triangles = masks};
    cur.rtScenes[0] = &scene;

    for (int i = -1; i <= 1; i += 2) {
        const float alpha = i * 0.5f;
        const unsigned plan_hits = s_replayPlanHits;
        assert(fi_build_replay(&cur, &prev, 1, alpha) == 356);
        fi_tex_rewrite(&cur, &prev, alpha);
        if (i > 0) assert(s_replayPlanHits == plan_hits + 1);
        assert(s_replayRtMatrices[0].position == 0);
        assert(s_replayRtMatrices[1].position == 5 && s_replayRtMatrices[1].normal == 58);
        assert(s_replayRtMatrices[2].position == 99 && s_replayRtMatrices[2].normal == 152);
        assert(memcmp(s_replayBuf + 99, s_replayBuf + s_replayRtMatrices[3].position, 48) == 0);
        assert(memcmp(s_replayBuf + 152, s_replayBuf + s_replayRtMatrices[3].normal, 36) == 0);
        assert(memcmp(s_replayBuf + fi_rt_texture_output(&cur, 0)->out + 5,
                      s_replayBuf + fi_rt_texture_output(&cur, 1)->out + 5, 32) == 0);
        const Mp6RtSceneSnapshot *pose = fi_rt_pose(&scene, NULL, &cur, alpha, NULL);
        assert(pose == &copy);
        const float *rod = pose->triangles[0].position[0];
        assert(fabsf(rod[0] - (10 + 2*alpha - 1600*cos(angle/2))) < .003f);
        assert(fabsf(rod[1] - i*1600*sin(angle/2)) < .003f);
        assert(pose->triangles[1].position[0][0] == 85 + 2*alpha);
        assert(pose->triangles[2].position[0][0] == 5);
        const float *normal = pose->receivers[0].normal[0];
        const uint8_t *nr = s_replayBuf + s_replayRtMatrices[2].normal;
        const float y = 1 - 2*alpha;
        const float nx = rd_bef32(nr) + rd_bef32(nr + 4)*y;
        const float ny = rd_bef32(nr + 12) + rd_bef32(nr + 16)*y;
        const float length = sqrtf(nx*nx + ny*ny);
        assert(fabsf(normal[0] - nx/length) < 1e-6f);
        assert(fabsf(normal[1] - ny/length) < 1e-6f);
        assert(pose->receivers[0].lightMask == 4);
        assert(fabsf(pose->masked_triangles[0].uv[0][0] - (.31f + alpha * .03f)) < 1e-6f);
        assert(pose->masked_triangles[0].uv[0][1] == .4f && pose->masked_triangles[0].maskIndex == 1);

        /* A hidden reflector has no direct light mask. Its normal must
           follow the skinned pose on interpolated frames as well. */
        receivers[0].lightMask = 0;
        receivers[0].diffuse = 0x040000ff;
        pose = fi_rt_pose(&scene, NULL, &cur, alpha, NULL);
        assert(pose == &copy && pose->receivers[0].diffuse == 0x040000ff);
        assert(!pose->receivers[0].lightMask);
        assert(fabsf(pose->receivers[0].normal[0][0] - nx/length) < 1e-6f);
        assert(fabsf(pose->receivers[0].normal[0][1] - ny/length) < 1e-6f);
        receivers[0].lightMask = 4;
        receivers[0].diffuse = 0;
        fi_rt_pose(&scene, NULL, &cur, alpha, NULL);
    }
    assert(real[0].position[0][0] == -1590 && real[1].position[0][0] == 85);
    assert(receivers[0].normal[0][0] == -.447214f);
    assert(masks[0].uv[0][0] == .31f);

    /* The first caster stays in its original pose. The remaining disjoint
       ranges include a partial final job and exercise positions, normals and UVs. */
    static Mp6RtTriangle inputs[LARGE_TRIS];
    static Mp6RtReceiver lights[LARGE_TRIS];
    static Mp6RtReplayTriangle locals[LARGE_TRIS];
    static Mp6RtMaskedTriangle opacity[LARGE_TRIS];
    Mp6RtCaster groups[LARGE_CASTERS];
    Mp6RtTriangle expected_positions[3];
    Mp6RtReceiver expected_receivers[3];
    Mp6RtMaskedTriangle expected_masks[3];
    memcpy(expected_positions, output, sizeof(expected_positions));
    memcpy(expected_receivers, receiver_output, sizeof(expected_receivers));
    memcpy(expected_masks, masked_output, sizeof(expected_masks));
    Mp6RtSceneSnapshot large = scene;
    large.triangles = inputs;
    large.receivers = lights;
    large.masked_triangles = opacity;
    large.replay_triangles = locals;
    large.casters = groups;
    large.caster_count = LARGE_CASTERS;
    large.triangle_count = LARGE_TRIS;
    for (unsigned i = 0; i < LARGE_CASTERS; ++i) {
        const unsigned type = (i + 2) % 3;
        groups[i] = casters[type];
        groups[i].first_triangle = i * TRIS_PER_CASTER + 1;
        groups[i].triangle_count = TRIS_PER_CASTER - 2;
        for (unsigned j = i * TRIS_PER_CASTER; j < (i + 1) * TRIS_PER_CASTER; ++j) {
            inputs[j] = real[type];
            lights[j] = receivers[type];
            locals[j] = local[type];
            opacity[j] = masks[type];
        }
    }
    assert(fi_rt_pose(&large, NULL, &cur, .5f, NULL) == &copy);
    assert(parallel_jobs > 1);
    for (unsigned j = 0; j < LARGE_TRIS; ++j) {
        const unsigned type = (j / TRIS_PER_CASTER + 2) % 3;
        const int gap = j % TRIS_PER_CASTER == 0 || j % TRIS_PER_CASTER == TRIS_PER_CASTER - 1;
        assert(memcmp(&output[j], gap ? &inputs[j] : &expected_positions[type], sizeof(output[j])) == 0);
        assert(memcmp(&receiver_output[j], gap ? &lights[j] : &expected_receivers[type], sizeof(receiver_output[j])) == 0);
        assert(memcmp(&masked_output[j], gap ? &opacity[j] : &expected_masks[type], sizeof(masked_output[j])) == 0);
    }

    /* Out-of-order ranges must be filled up front. No worker may treat
       them as an ordered sequence of gaps, even in a large scene. */
    Mp6RtCaster tmp = groups[2];
    groups[2] = groups[3];
    groups[3] = tmp;
    parallel_jobs = 0;
    assert(fi_rt_pose(&large, NULL, &cur, .5f, NULL) == &copy);
    assert(parallel_jobs == 0);
    for (unsigned j = 0; j < LARGE_TRIS; ++j) {
        const unsigned type = (j / TRIS_PER_CASTER + 2) % 3;
        const int gap = j % TRIS_PER_CASTER == 0 || j % TRIS_PER_CASTER == TRIS_PER_CASTER - 1;
        assert(!memcmp(&output[j], gap ? &inputs[j] : &expected_positions[type], sizeof(output[j])));
    }
    const unsigned last = LARGE_CASTERS - 1;
    groups[last].triangle_count = TRIS_PER_CASTER;
    assert(fi_rt_pose(&large, NULL, &cur, .5f, NULL) == &large);
    assert(parallel_jobs == 0);

    /* A non-finite component at the last corner discards the entire
       transformed triangle. Bad normals must not disable a valid neighbor. */
    for (unsigned axis = 0; axis < 3; ++axis) {
        const float saved = local[0].position[2][axis];
        const float old_normal = new_arena[6 + axis];
        local[0].position[2][axis] = NAN;
        new_arena[6 + axis] = INFINITY;
        const Mp6RtSceneSnapshot *pose = fi_rt_pose(&scene, NULL, &cur, .5f, NULL);
        assert(pose == &copy && !memcmp(&pose->triangles[0], &real[0], sizeof(real[0])));
        assert(!pose->receivers[0].lightMask);
        assert(!memcmp(&pose->triangles[1], &expected_positions[1], sizeof(real[1])));
        local[0].position[2][axis] = saved;
        new_arena[6 + axis] = old_normal;
    }

    /* The TEX0 load is still represented if the position mapping is absent
       or refers to an offscreen matrix omitted from the replay map. */
    const uint32_t missing_positions[] = {UINT32_MAX, 0};
    for (unsigned i = 0; i < 2; ++i) {
        casters[0].replay_position = missing_positions[i];
        const Mp6RtSceneSnapshot *pose = fi_rt_pose(&scene, NULL, &cur, .5f, NULL);
        assert(pose == &copy && pose->triangles[0].position[0][0] == -1590);
        assert(pose->receivers[0].normal[0][0] == -.447214f);
        assert(fabsf(pose->masked_triangles[0].uv[0][0] - .325f) < 1e-6f);
    }
    casters[0].replay_position = 2;

    /* A culled caster has no GX load. Stable camera motion moves its sealed
       geometry even when there are no per-batch replay triangles. */
    const float previous_view[3][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}};
    const float current_view[3][4] = {{1, 0, 0, 2}, {0, 1, 0, -4}, {0, 0, 1, 0}};
    camera_current_view = current_view;
    camera_previous_view = previous_view;
    casters[2].flags = MP6_RT_CASTER_CAMERA_CULLED;
    casters[2].replay_position = UINT32_MAX;
    scene.replay_triangles = NULL;
    const Mp6RtSceneSnapshot *camera_pose = fi_rt_pose(&scene, NULL, &cur, -.25f, NULL);
    assert(camera_pose == &copy && camera_pose->masked_triangles == masks);
    assert(camera_pose->triangles[2].position[0][0] == 4.5f);
    assert(camera_pose->triangles[2].position[0][1] == 1.0f);
    assert(camera_pose->triangles[2].position[0][2] == -100.0f);
    assert(!camera_pose->receivers[2].lightMask);
    assert(real[2].position[0][0] == 5.0f && real[2].position[0][1] == 0.0f);
    camera_cut = 1;
    assert(fi_rt_pose(&scene, NULL, &cur, .25f, NULL) == &scene);
    camera_cut = 0;
    camera_current_view = previous_view;
    assert(fi_rt_pose(&scene, NULL, &cur, .75f, NULL) == &scene);

    /* A stock shadow-pass mesh has no GX position ordinal. Blend its recorded
       pose across ticks in one camera space, then pose the projector too. */
    camera_current_view = current_view;
    casters[2].flags = MP6_RT_CASTER_PROJECTOR_ONLY | MP6_RT_CASTER_AUTHORED_SHADOW |
                       MP6_RT_CASTER_AUTHORED_ONLY;
    scene.authored_shadow_position[0] = 10;
    scene.authored_shadow_position[1] = 20;
    scene.authored_shadow_position[2] = 30;
    for (unsigned axis = 0; axis < 3; ++axis) scene.authored_shadow_axes[axis][axis] = 1;
    Mp6RtTriangle earlier_triangles[3] = {0};
    earlier_triangles[2].position[0][0] = 3;
    earlier_triangles[2].position[0][1] = 8;
    earlier_triangles[2].position[0][2] = -100;
    Mp6RtCaster earlier_casters[3];
    memcpy(earlier_casters, casters, sizeof(casters));
    Mp6RtSceneSnapshot earlier = scene;
    earlier.triangles = earlier_triangles;
    earlier.casters = earlier_casters;

    const Mp6RtSceneSnapshot *projector_pose = fi_rt_pose(&scene, &earlier, &cur, -.5f, NULL);
    assert(projector_pose == &copy && projector_pose->triangles[2].position[0][0] == 4);
    assert(projector_pose->triangles[2].position[0][1] == 4);
    assert(projector_pose->authored_shadow_position[0] == 9 && projector_pose->authored_shadow_position[1] == 22);
    assert(scene.authored_shadow_position[0] == 10 && real[2].position[0][1] == 0);
    earlier_casters[2].generation++;
    projector_pose = fi_rt_pose(&scene, &earlier, &cur, -.5f, NULL);
    assert(projector_pose->triangles[2].position[0][1] == 2);

    /* A pivot can stay fixed while the rest of a shadow mesh rotates. */
    camera_current_view = previous_view;
    earlier_casters[2].generation = casters[2].generation;
    memcpy(earlier_triangles, real, sizeof(real));
    earlier_triangles[2].position[1][0] = -8;
    projector_pose = fi_rt_pose(&scene, &earlier, &cur, -.25f, NULL);
    assert(projector_pose == &copy && projector_pose->triangles[2].position[1][0] == -2);

    const float rotated_view[3][4] = {{0, -1, 0, 0}, {1, 0, 0, 0}, {0, 0, 1, 0}};
    camera_current_view = rotated_view;
    projector_pose = fi_rt_pose(&scene, NULL, &cur, .5f, NULL);
    const float diagonally = (float)sqrt(0.5);
    assert(fabsf(projector_pose->triangles[2].position[0][0] - 5 * diagonally) < 1e-5f);
    assert(fabsf(projector_pose->triangles[2].position[0][1] - 5 * diagonally) < 1e-5f);
    assert(fabsf(projector_pose->authored_shadow_axes[0][1] - diagonally) < 1e-5f);
    assert(fabsf(projector_pose->authored_shadow_axes[1][0] + diagonally) < 1e-5f);

    casters[2].flags = MP6_RT_CASTER_CAMERA_CULLED;
    camera_current_view = camera_previous_view = NULL;
    scene.replay_triangles = local;
    retained = 0;

    s_defBlended = 0;
    camera_cut = 1;
    fi_replay_plan_invalidate();
    cur.rtTextureCount = 3; /* An untracked GX load makes UV pairing unsafe. */
    assert(fi_build_replay(&cur, &prev, 1, -0.5f));
    fi_tex_rewrite(&cur, &prev, -0.5f);
    assert(rd_bef32(s_replayBuf + s_texOut[0].out + 5 + 12) == .01f);
    assert(fi_rt_pose(&scene, NULL, &cur, -0.5f, NULL) == &scene);
    const unsigned memo_hits = s_replayMemoHits;
    assert(fi_build_replay(&cur, &prev, 0, 0));
    assert(fi_build_replay(&cur, &prev, 0, 0));
    assert(s_replayMemoHits == memo_hits + 1);
    assert(fi_rt_pose(&scene, NULL, &cur, 0, NULL) == &scene && retained == 2);
    mp6_fi_savestate_reset();
    assert(!s_replayRtMatrices && !s_replayRtMatrixCount);
    return 0;
}
'''
        with tempfile.TemporaryDirectory(prefix='rt-pose-', dir=ROOT / 'build') as temporary:
            folder = Path(temporary)
            (folder / 'replay-under-test.inc').write_text(replay_test_source(), encoding='utf-8')
            (folder / 'pose.c').write_text(fixture, encoding='utf-8')
            executable = folder / 'pose.exe'
            result = subprocess.run(
                [build.ZIG, 'cc', '-std=c11', '-O2', '-UNDEBUG', '-DMP6_FI_REPLAY_TEST',
                 '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
                 '-I', str(folder), '-I', str(ROOT / 'include'), '-I', str(ROOT / 'src/host'),
                 '-I', str(ROOT / 'tests/native'), '-I', str(ROOT / 'third_party/aurora/include'),
                 str(folder / 'pose.c'), '-o', str(executable)],
                capture_output=True, text=True, timeout=90)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(executable)], capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
