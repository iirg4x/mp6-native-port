#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <utility>

using Uint32 = uint32_t;
using s32 = int32_t;
constexpr int PAD_MAX_CONTROLLERS = 4;
constexpr int PAD_KEY_INVALID = -1;
#include "port_types.inc"

struct Pad {
    int port;
    ControllerIdentity identity;
};
struct GameController {
    Pad* m_controller;
};
static std::array<PortPreference, PAD_MAX_CONTROLLERS> g_portPreferences;
// Visit larger instance IDs first to catch accidental iteration-order ties.
static std::map<Uint32, GameController, std::greater<>> g_GameControllers;
static int changes;
static void ensure_port_preferences_loaded() {}
static ControllerIdentity controller_identity(const GameController& pad) { return pad.m_controller->identity; }
static int SDL_GetGamepadPlayerIndex(const Pad* pad) { return pad->port; }
static void SDL_SetGamepadPlayerIndex(Pad* pad, int port) {
    for (auto& [id, other] : g_GameControllers)
        assert(port < 0 || other.m_controller == pad || other.m_controller->port != port);
    ++changes;
    pad->port = port;
}
static const char* SDL_StringToGUID(const char* text) { return text; }
static void SDL_GetJoystickGUIDInfo(const char* guid, uint16_t* vendor, uint16_t* product, void*, void*) {
    *vendor = 1;
    *product = guid[0] == 'A' ? 2 : 3;
}
static uint32_t SDL_GetMouseState(float*, float*) { return 1; }

#include "port_rules.inc"

int main() {
    Pad a{1, {"A-usb", "AA:12"}}, b{0, {"A-usb", "BB:34"}}, c{2, {"B", ""}}, d{3, {"C", ""}};
    g_GameControllers = {{4, {&a}}, {2, {&b}}, {3, {&c}}, {1, {&d}}};
    apply_port_preferences();
    assert(changes == 0);
    auto generic = PortPreference{PortPreferenceState::Controller, {"A-usb", ""}};
    g_portPreferences[0] = generic;
    g_portPreferences[1] = {PortPreferenceState::Controller, {"A-usb", "aa-12"}};
    apply_port_preferences();
    assert(a.port == 1 && b.port == 0 && changes == 0);
    // A transport change can change the GUID. The registered serial still
    // wins the same-model contest, even if its port is currently occupied.
    g_portPreferences[1].identity.guid = "A-bluetooth";
    a.port = 0;
    b.port = 1;
    apply_port_preferences();
    assert(a.port == 1 && b.port == 0 && c.port == 2 && d.port == 3);
    // A missing named controller should leave its reserved port free.
    g_GameControllers.erase(4);
    apply_port_preferences();
    assert(b.port == 0);
    a.port = -1;
    g_GameControllers[8] = {&a};
    apply_port_preferences();
    assert(a.port == 1 && b.port == 0);

    // Removing player one must leave an indistinguishable player two in
    // place. When both are unassigned, use stable connection order.
    g_portPreferences[1] = generic;
    g_GameControllers.erase(2);
    apply_port_preferences();
    assert(a.port == 1);
    b.port = a.port = -1;
    g_GameControllers[5] = {&b};
    g_portPreferences[2].state = PortPreferenceState::None;
    apply_port_preferences();
    assert(b.port == 0 && a.port == 1 && c.port == -1 && d.port == 3);
    const int steady = changes;
    apply_port_preferences();
    assert(changes == steady);

    const bool keys[] = {false, true, true};
    assert(binding_pressed(1, keys, 2) && !binding_pressed(0, keys, 2));
    assert(!binding_pressed(2, keys, 2) && !binding_pressed(1, nullptr, 2));
    assert(!binding_pressed(-1, keys, 2) && binding_pressed(-2, keys, 2));
    assert(!binding_pressed(-3, keys, 2) && !binding_pressed(-7, keys, 2));
}
