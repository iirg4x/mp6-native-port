// The merge of several cameras' ray tracing captures into one scene
// (src/gx/mp6_rt_shared_scene.hpp), on a made-up world seen by two cameras.
#include "mp6_rt_shared_scene.hpp"

#include <cstdio>
#include <cstdlib>
#include <random>

namespace native = aurora::gfx::raytracing;
namespace shared = mp6::rt::shared;

static void check(bool ok, const char *what) {
    if (ok) return;
    std::fprintf(stderr, "FAILED: %s\n", what);
    std::exit(1);
}

struct View {
    float r[3][3];
    float t[3];
    void apply(const float in[3], float out[3]) const {
        for (int a = 0; a < 3; ++a) out[a] = r[a][0] * in[0] + r[a][1] * in[1] + r[a][2] * in[2] + t[a];
    }
};

// One camera's capture of the world's objects it draws.
struct Capture {
    std::vector<Mp6RtTriangle> triangles;
    std::vector<Mp6RtReceiver> receivers;
    std::vector<Mp6RtCaster> casters;
    Mp6RtSceneSnapshot scene{};
    native::RayDesc desc{};
    std::array<native::ShadowLight, MP6_RT_MAX_LIGHTS> lights{};

    void add(int model, const std::vector<Mp6RtTriangle> &world, const View &view, const float offset[3]) {
        Mp6RtCaster caster{};
        caster.first_triangle = triangles.size();
        caster.triangle_count = world.size();
        caster.model = model;
        std::snprintf(caster.object, sizeof(caster.object), "object%d", model);
        casters.push_back(caster);
        for (const auto &triangle : world) {
            Mp6RtTriangle seen{};
            Mp6RtReceiver receiver{};
            for (int v = 0; v < 3; ++v) {
                const float moved[3] = {triangle.position[v][0] + offset[0], triangle.position[v][1] + offset[1],
                                        triangle.position[v][2] + offset[2]};
                view.apply(moved, seen.position[v]);
                const float up[3] = {0, 1, 0};
                for (int a = 0; a < 3; ++a)
                    receiver.normal[v][a] = view.r[a][0] * up[0] + view.r[a][1] * up[1] + view.r[a][2] * up[2];
            }
            receiver.lightMask = 1;
            triangles.push_back(seen);
            receivers.push_back(receiver);
        }
    }

    void finish(const View &view) {
        scene.triangles = triangles.data();
        scene.receivers = receivers.data();
        scene.triangle_count = triangles.size();
        scene.casters = casters.data();
        scene.caster_count = casters.size();
        desc = {};
        desc.triangles = triangles;
        desc.triangleReceivers = receivers;
        desc.directLighting = true;
        // A sun, the same in the world for every camera.
        const float sun[3] = {0.6f, 0.8f, 0.0f};
        lights[0] = {};
        for (int a = 0; a < 3; ++a)
            lights[0].positionOrDirection[a] = view.r[a][0] * sun[0] + view.r[a][1] * sun[1] + view.r[a][2] * sun[2];
        lights[0].intensity = 1;
        desc.lights = {lights.data(), 1};
    }
};

int main() {
    std::mt19937 random(606);
    std::uniform_real_distribution<float> spread(-900.0f, 900.0f), size(-25.0f, 25.0f);
    const auto object = [&](size_t count) {
        std::vector<Mp6RtTriangle> triangles(count);
        const float centre[3] = {spread(random), spread(random), spread(random)};
        for (auto &triangle : triangles)
            for (auto &vertex : triangle.position)
                for (int a = 0; a < 3; ++a) vertex[a] = centre[a] + size(random);
        return triangles;
    };
    std::vector<std::vector<Mp6RtTriangle>> world;
    for (int i = 0; i < 40; ++i) world.push_back(object(8 + size_t(i % 5)));
    const auto playerOne = object(30), playerTwo = object(34), mover = object(12);

    // Two cameras: the first looks down the axes, the second is turned and moved.
    const View one{{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}, {0, 0, -1500}};
    const float c = std::cos(0.7f), s = std::sin(0.7f);
    const View two{{{c, 0, s}, {0, 1, 0}, {-s, 0, c}}, {120, -40, -1700}};
    const float still[3] = {0, 0, 0}, nudged[3] = {3, 0, 0};

    Capture first, second;
    for (size_t i = 0; i < world.size(); ++i) {
        first.add(int(i), world[i], one, still);
        second.add(int(i), world[i], two, still);
    }
    first.add(100, playerOne, one, still);   // only the first camera draws it
    second.add(101, playerTwo, two, still);  // only the second
    first.add(102, mover, one, still);       // both draw it, posed apart
    second.add(102, mover, two, nudged);
    first.finish(one);
    second.finish(two);
    const size_t firstCount = first.triangles.size(), secondCount = second.triangles.size();

    shared::Scene scene;
    shared::Camera cameras[2] = {{&first.scene, &first.desc, first.lights.data()},
                                 {&second.scene, &second.desc, second.lights.data()}};
    check(shared::merge(scene, cameras), "two cameras over one world merge");

    // The world once, then what only the second camera has: its player and its pose of the mover.
    check(scene.triangles.size() == firstCount + playerTwo.size() + mover.size(), "merged triangle count");
    check(first.desc.sharedScene && second.desc.sharedScene && !first.desc.followPrevious &&
          second.desc.followPrevious, "first camera brings the scene, the second follows");
    check(first.desc.cameraBit == 1 && second.desc.cameraBit == 2, "camera bits");
    check(second.desc.triangles.data() == scene.triangles.data() &&
          first.desc.triangles.size() == scene.triangles.size(), "both descriptions read the merged scene");
    size_t everyone = 0, onlyFirst = 0, onlySecond = 0;
    for (const auto &mask : scene.masks) {
        const uint32_t owners = MP6RT_CAMERA_OWNERS(mask);
        everyone += owners == 0;
        onlyFirst += owners == 1;
        onlySecond += owners == 2;
    }
    size_t worldCount = 0;
    for (const auto &triangles : world) worldCount += triangles.size();
    check(everyone == worldCount, "the world belongs to every camera");
    check(onlyFirst == playerOne.size() + mover.size(), "the first camera's player and pose are its own");
    check(onlySecond == playerTwo.size() + mover.size(), "the second camera's player and pose are its own");
    check(std::memcmp(scene.triangles.data(), first.triangles.data(), firstCount * sizeof(Mp6RtTriangle)) == 0,
          "the first camera's capture is untouched");

    // The second camera's transform takes its view space onto the first's.
    double worst = 0;
    for (size_t t = 0; t < secondCount; ++t) {
        if (second.casters.back().first_triangle <= t) break; // its mover is posed apart
        for (int v = 0; v < 3; ++v) {
            const float *in = second.triangles[t].position[v];
            for (int a = 0; a < 3; ++a) {
                const auto &m = second.desc.sceneFromView[a];
                const double moved = m[0] * in[0] + m[1] * in[1] + m[2] * in[2] + m[3];
                if (t < worldCount) worst = std::max(worst, std::abs(moved - first.triangles[t].position[v][a]));
            }
        }
    }
    check(worst < 0.02, "view-to-scene transform lands the shared world");
    // Its own triangles arrive in scene space, where the first camera would see them.
    {
        const size_t ownBegin = firstCount;
        float expected[3];
        one.apply(playerTwo[0].position[0], expected);
        double miss = 0;
        for (int a = 0; a < 3; ++a) miss = std::max(miss, double(std::abs(scene.triangles[ownBegin].position[0][a] - expected[a])));
        check(miss < 0.02, "the second camera's own triangles are moved into scene space");
        const float expectedNormal[3] = {0, 1, 0};
        for (int a = 0; a < 3; ++a)
            check(std::abs(scene.receivers[ownBegin].normal[0][a] - expectedNormal[a]) < 1e-3f,
                  "its receiver normals are turned into scene space");
    }
    for (int a = 0; a < 3; ++a)
        check(second.lights[0].positionOrDirection[a] == first.lights[0].positionOrDirection[a],
              "the cameras use one set of lights, in scene space");

    // The second camera swaps a texture on a later triangle of one
    // otherwise identical draw. All its UVs must address its own tile.
    {
        Capture a, b;
        for (size_t i = 0; i < world.size(); ++i) {
            a.add(int(i), world[i], one, still);
            b.add(int(i), world[i], two, still);
        }
        a.finish(one);
        b.finish(two);
        shared::Camera pair[2] = {{&a.scene, &a.desc, a.lights.data()}, {&b.scene, &b.desc, b.lights.data()}};
        a.desc.globalIllumination = true;
        check(!shared::merge(scene, pair), "cameras with different GI settings stay separate");
        b.desc.globalIllumination = true;
        constexpr uint32_t blocks = MP6RT_DIFFUSE_TILE_BLOCKS + 1;
        std::array<native::DiffuseBlock, blocks> red{}, blue{};
        red[0].word[0] = 1;
        blue[0].word[0] = 2;
        red.back().word[3] = blue.back().word[3] = MP6RT_DIFFUSE_TILE_BLOCKS;
        a.desc.diffuseBlocks = red;
        b.desc.diffuseBlocks = blue;
        const size_t last = world.front().size() - 1;
        for (auto* surface : {&a.receivers[last], &b.receivers[last]}) {
            surface->diffuse = 0x01ffffff;
            surface->diffuseMap = blocks;
        }
        check(shared::merge(scene, pair), "different GI tiles can share other geometry");
        check(scene.receivers.size() == a.receivers.size() + world.front().size(), "different tiles retain both draws");
        check(scene.diffuseBlocks.size() == 2 * blocks && scene.receivers[last].diffuseMap == blocks &&
              scene.receivers.back().diffuseMap == 2 * blocks, "second view rebases its GI mappings");
        // A successful merge replaces both descriptors and their lights.
        // Start again from each camera's original capture for each finish.
        for (uint32_t difference : {0u, 1u, MP6RT_MATERIAL_METAL}) {
            a.finish(one);
            b.finish(two);
            a.desc.globalIllumination = b.desc.globalIllumination = true;
            a.desc.diffuseBlocks = b.desc.diffuseBlocks = red;
            a.receivers[last].pbr = MP6RT_MATERIAL_PBR | 70u;
            b.receivers[last].pbr = a.receivers[last].pbr ^ difference;
            check(shared::merge(scene, pair), "physical materials can share other geometry");
            if (!difference) {
                check(scene.receivers.size() == a.receivers.size(), "matching physical materials share the draw");
                continue;
            }
            check(scene.receivers.size() == a.receivers.size() + world.front().size(),
                  "a change of roughness or metal on a later triangle keeps both materials");
            check(scene.receivers.back().pbr == b.receivers[last].pbr, "the second camera keeps its material");
        }
    }

    // Different lights, or different worlds: nothing is merged and nothing is touched.
    {
        Capture a, b;
        for (size_t i = 0; i < world.size(); ++i) {
            a.add(int(i), world[i], one, still);
            b.add(int(i), world[i], two, still);
        }
        a.finish(one);
        b.finish(two);
        b.lights[0].positionOrDirection[0] += 0.2f;
        shared::Camera pair[2] = {{&a.scene, &a.desc, a.lights.data()}, {&b.scene, &b.desc, b.lights.data()}};
        check(!shared::merge(scene, pair), "cameras under different lights keep their own scenes");
        check(!a.desc.sharedScene && !b.desc.sharedScene && b.desc.triangles.data() == b.triangles.data(),
              "a refused merge leaves the descriptions alone");
    }
    {
        Capture a, b;
        for (size_t i = 0; i < 20; ++i) a.add(int(i), world[i], one, still);
        for (size_t i = 20; i < 40; ++i) b.add(int(i), world[i], two, still);
        a.finish(one);
        b.finish(two);
        shared::Camera pair[2] = {{&a.scene, &a.desc, a.lights.data()}, {&b.scene, &b.desc, b.lights.data()}};
        check(!shared::merge(scene, pair), "cameras over different worlds keep their own scenes");
    }
    std::puts("shared scene selftest passed");
    return 0;
}
