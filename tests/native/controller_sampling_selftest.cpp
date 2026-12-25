#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <map>
#include <aurora/button_sample.h>

using Uint32 = uint32_t;
using u32 = uint32_t;
using Uint8 = uint8_t;
using Sint16 = int16_t;
using SDL_GamepadButton = int;
using SDL_GamepadAxis = int;
constexpr int SDL_GAMEPAD_BUTTON_COUNT = 24, SDL_GAMEPAD_AXIS_COUNT = 6, PAD_MAX_CONTROLLERS = 4;
static uint64_t clockNs;
static uint64_t SDL_GetTicksNS() { return clockNs; }
static bool SDL_GetGamepadButton(uint64_t held, int button) { return (held >> button) & 1; }

namespace aurora::input {
struct GameController {
    uint64_t m_controller{}, m_pressedLatchNs{};
    AuroraButtonSample m_buttons{};
};
static std::map<u32, GameController> g_GameControllers;
#include "pad_sample.inc"
}

namespace Rml {
namespace Input {
enum KeyIdentifier { KI_UNKNOWN, KI_RETURN, KI_LEFT, KI_RIGHT, KI_DOWN, KI_UP, KI_NEXT, KI_PRIOR, KI_F1 };
}
struct Context {
    int down[16]{}, up[16]{};
    void ProcessKeyDown(Input::KeyIdentifier key, int) { ++down[key]; }
    void ProcessKeyUp(Input::KeyIdentifier key, int) { ++up[key]; }
    void ProcessMouseLeave() {}
} ui;
}
namespace aurora::rmlui { static auto get_context() { return &Rml::ui; } }

namespace menu {
using namespace Rml::Input;
using PADAxis = int;
using PADAxisSign = int;
using PADButton = u32;
constexpr int AXIS_SIGN_POSITIVE=1, AXIS_SIGN_NEGATIVE=-1, PAD_TRIGGER_R=2, PAD_BUTTON_START=4;
enum { SDL_EVENT_GAMEPAD_BUTTON_DOWN, SDL_EVENT_GAMEPAD_BUTTON_UP, SDL_EVENT_GAMEPAD_AXIS_MOTION,
       SDL_EVENT_GAMEPAD_REMOVED, SDL_EVENT_WINDOW_FOCUS_LOST, SDL_EVENT_FINGER_DOWN,
       SDL_EVENT_FINGER_MOTION, SDL_EVENT_FINGER_UP, SDL_EVENT_FINGER_CANCELED };
struct ButtonEvent { u32 which, button; };
struct SDL_GamepadAxisEvent { u32 which, axis; int value; };
struct SDL_Event { int type; ButtonEvent gbutton{}; SDL_GamepadAxisEvent gaxis{}; };
void reset_input_state();
void sync_input_block() {}
bool handle_touch_menu_tap(Rml::Context&, const SDL_Event&) { return false; }
bool find_event_port(u32 id, u32& port) {
    if (id >= PAD_MAX_CONTROLLERS) return false;
    port=id;
    return true;
}
bool find_event_pad_button(const ButtonEvent& ev, u32& port, PADButton& button) {
    button=1u << ev.button;
    return find_event_port(ev.which, port);
}
bool find_mapped_pad_axis(u32, SDL_GamepadAxis, PADAxisSign, PADAxis&) { return false; }
PADButton pad_button_from_axis(PADAxis) { return 0; }
KeyIdentifier map_gamepad_axis(const SDL_GamepadAxisEvent&, int sign) { return sign==1 ? KI_RIGHT : KI_LEFT; }
KeyIdentifier map_gamepad_button(const ButtonEvent& ev) {
    return ev.button==0 ? KI_RETURN : ev.button==1 ? KI_NEXT : ev.button==2 ? KI_UNKNOWN : KI_DOWN;
}
#include "menu_sample.inc"
void reset_input_state() { clear_gamepad_repeats(); }
}

int main() {
    using namespace aurora::input;
    auto& pad=g_GameControllers[0];
    const auto read=[&](uint64_t held, bool discard=false) {
        pad.m_controller=held;
        sample_gamepad_buttons(&pad, discard);
        assert(gamepad_button_down(&pad, 0)==bool(pad.m_buttons.reported & 1));
        return pad.m_buttons.reported;
    };
    // Frame-thread pump sees the live button first, dispatch sees it a tick later.
    assert(read(1)==1);
    latch_button_down(0,0);
    assert(read(1)==1 && read(1)==1 && read(0)==0);
    assert(read(1)==1);
    latch_button_down(0,0);
    assert(read(0)==0 && read(0)==0);
    // Duplicate notifications, a completed tap, a held button and a true re-press.
    latch_button_down(0,0);
    latch_button_down(0,0);
    assert(read(0)==1 && read(0)==0 && read(0)==0);
    latch_button_down(0,0);
    assert(read(1)==1);
    latch_button_down(0,1);
    assert(read(1)==3 && read(1)==1 && read(0)==0);
    latch_button_down(0,0);
    assert(read(1)==1 && read(0)==0);
    latch_button_down(0,0);
    assert(read(0,true)==0 && read(0)==0);

    using namespace menu;
    auto key=[](u32 port, u32 button, bool down) {
        handle_event({down ? SDL_EVENT_GAMEPAD_BUTTON_DOWN : SDL_EVENT_GAMEPAD_BUTTON_UP, {port,button}});
    };
    auto& ui=Rml::ui;
    key(0,0,true); key(0,0,true);
    clockNs=900000000;
    update_input();
    assert(ui.down[KI_RETURN]==1);
    key(1,0,true); key(1,0,false); key(0,0,true);
    assert(ui.down[KI_RETURN]==2 && ui.up[KI_RETURN]==1);
    key(0,0,false); key(0,0,true); key(0,0,false);
    assert(ui.down[KI_RETURN]==3 && ui.up[KI_RETURN]==3);
    key(0,3,true); key(0,3,true);
    clockNs+=300000000;
    update_input();
    assert(ui.down[KI_DOWN]==1);
    clockNs+=40000000;
    update_input();
    assert(ui.down[KI_DOWN]==2);
    key(0,3,false);
    key(0,1,true); key(0,2,true); key(0,2,true); key(0,1,true);
    clockNs+=500000000;
    update_input();
    assert(ui.down[KI_F1]==1 && ui.down[KI_NEXT]==0 && ui.down[KI_DOWN]==2);
    key(0,1,false); key(0,2,false);
    handle_event({SDL_EVENT_GAMEPAD_AXIS_MOTION, {}, {0,0,18000}});
    handle_event({SDL_EVENT_GAMEPAD_AXIS_MOTION, {}, {0,0,15000}});
    handle_event({SDL_EVENT_GAMEPAD_AXIS_MOTION, {}, {0,0,19000}});
    assert(ui.down[KI_RIGHT]==1);
    handle_event({SDL_EVENT_GAMEPAD_AXIS_MOTION, {}, {0,0,0}});
    assert(ui.up[KI_RIGHT]==1);
    handle_event({SDL_EVENT_WINDOW_FOCUS_LOST});
    key(0,0,true);
    assert(ui.down[KI_RETURN]==4);
}
