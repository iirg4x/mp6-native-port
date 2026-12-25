// Build without Rml, a GPU, a clock or a game. Exercise the production
// decisions by advancing an explicit display timestamp and changing inputs.
#include "../../src/gx/ui/settings_inputs.hpp"
#include "../../src/gx/ui/settings_options.hpp"
#include "../../src/gx/ui/storybook_controls.hpp"
#include "../../src/gx/ui/storybook_motion.hpp"
#include <cassert>
#include <cmath>
#include <cstring>

using namespace mp6::ui;

static StorybookState spread() {
    StorybookState book;
    book.chapters = {"Picture", "Sound", "Controls", "Game", "Extras"};
    for (int i = 0; i < 16; ++i) {
        StorybookRow row;
        row.label = "Option " + std::to_string(i);
        row.value = "A";
        row.group = i < 4 ? "One" : i < 8 ? "Two" : "Three";
        row.adjustable = true;
        book.rows.push_back(row);
    }
    book.layout();
    return book;
}

static void check_refresh(int hz) {
    StorybookMotion motion;
    motion.set_state(spread(), 0);
    motion.enter(true, 0);
    assert(motion.sample(0).book == 0);
    assert(motion.sample(.16).book == 0);
    assert(motion.entering(.599) && !motion.entering(.601));
    assert(motion.sample(.6).book == 1);
    assert(motion.sample(.57).leftHost == 0 && motion.sample(.79).rightHost == 0);
    assert(motion.sample(1.1).leftHost == 1 && motion.sample(1.33).rightHost == 1);
    assert(motion.sample(.26).chapter_offset(0) == 112);
    assert(motion.sample(1.16).tabs_settled());
    assert(std::abs(motion.sample(.38).book - .5f) < 1e-5f);

    for (bool opening : {true, false}) {
        const double start = opening ? 0. : 2.;
        if (!opening) motion.leave(true, start);
        float last = opening ? 0 : 1;
        int moving = 0;
        const double slide = .44 * (opening ? 1. : .8 / 1.36);
        for (int i = 0; i <= 2 * hz; ++i) {
            const double now = start + double(i) / hz;
            const float y = motion.sample(now).book;
            const float step = opening ? y - last : last - y;
            assert(y == motion.sample(now).book);
            assert(step >= 0);
            // Smoothstep has a maximum slope of 1.5. No abrupt launch,
            // quantized updates, extrapolation or repeated in-flight poses.
            assert(step <= 1.5 / (slide * hz) + .00001);
            if (y > 0 && y < 1) {
                assert(step > 0);
                ++moving;
            }
            last = y;
        }
        assert(std::abs(moving - slide * hz) < 1.1);
        assert(last == (opening ? 1 : 0));
    }
    assert(!motion.exit_finished(2.799) && motion.exit_finished(2.801));
}

static void check_reversal_and_quiet_motion() {
    StorybookMotion motion;
    auto book = spread();
    motion.set_state(book, 10);
    motion.enter(true, 10);
    double time = 10.45;
    for (int i = 0; i < 10; ++i) {
        const auto pose = motion.sample(time);
        motion.leave(true, time);
        assert(motion.sample(time).book == pose.book);
        assert(!motion.exit_finished(time));
        time += .02;
        const auto closing = motion.sample(time);
        assert(closing.book < pose.book);
        motion.enter(true, time);
        assert(motion.sample(time).book == closing.book);
        assert(motion.sample(time).chapter_offset(2) == closing.chapter_offset(2));
        time += .034;
    }
    book.motion = false;
    motion.set_state(book, time);
    const auto quiet = motion.sample(time);
    assert(quiet.book == 1 && quiet.sky == 1 && quiet.tabs_settled());
    assert(!motion.entering(time) && !motion.turning(time));
    book.motion = true;
    motion.set_state(book, time + .01);
    assert(motion.sample(time + .01).book == 1);
    motion.leave(false, time + .02);
    assert(motion.exit_finished(time + .02));
}

static void check_navigation() {
    StorybookMotion motion;
    auto book = spread();
    motion.set_state(book, 0);
    const auto revision = motion.revision();
    const auto labels = motion.chapter_labels_revision();
    motion.set_state(book, .1);
    assert(motion.revision() == revision);
    book.selected = 1;
    motion.set_state(book, 1);
    const float moving = motion.sample(1.05).cursor;
    assert(moving > book.rows[0].top && moving < book.rows[1].top);
    book.selected = 3;
    motion.set_state(book, 1.05);
    assert(std::abs(motion.sample(1.05).cursor - moving) < .0001f);
    assert(!motion.turning(1.05) && motion.sample(1.25).cursor == book.selected_top());
    book.rows[3].value = "B";
    motion.set_state(book, 1.3);
    assert(!motion.sample(1.4).ink_settled() && motion.sample(1.55).ink_settled());
    book.selected = 4;
    motion.set_state(book, 2);
    assert(motion.forward() && motion.turning(2.279) && !motion.turning(2.281));
    assert(motion.previous().selected == 3 && motion.previous().rows[3].value == "B");
    book.selected = 0;
    motion.set_state(book, 3);
    assert(!motion.forward() && motion.turning(3.05));
    book.chapterIndex = 1;
    motion.set_state(book, 4);
    assert(motion.revision() > revision && motion.chapter_labels_revision() == labels);
    book.chapters[1] = "Audio";
    motion.set_state(book, 4.4);
    assert(motion.chapter_labels_revision() == labels + 1);

    StorybookMotion home, settings;
    StorybookState welcome;
    welcome.launcher = true;
    welcome.rows.resize(3);
    welcome.selected = 2;
    home.set_state(welcome, 5);
    assert(home.state().selected_top() == 2);
    settings.turn_from(home);
    assert(settings.handing_off(6));
    settings.enter(false, 6);
    settings.set_state(book, 6);
    assert(!settings.entering(6) && settings.handing_off(6.2));
    assert(settings.previous().launcher && !settings.handing_off(6.3));
    assert(settings.sample(6.1).chapter_offset(0) < settings.sample(6.1).chapter_offset(2));
    assert(settings.sample(7).tabs_settled());
}

static void check_pointer() {
    using namespace storybook_controls;
    auto book = spread();
    assert((book.pages == std::vector<int>{0, 4, 8, 13}));
    assert(book.headings.size() == 4 && book.headings.back().title == "Three");
    const float y = book.rows[1].top;
    assert(hit_test(book, 555, 200, y, 0, true).action == Action::StepLeft);
    assert(hit_test(book, 756, 200, y, 0, true).action == Action::StepRight);
    assert(hit_test(book, 410, 200, y, 0, true).action == Action::Activate);
    assert(hit_test(book, 410, 200, y, 0, false).action == Action::Focus);
    book.rows[1].disabled = true;
    assert(hit_test(book, 410, 200, y, 0, true).action == Action::None);
    book.rows[2].adjustable = false;
    assert(hit_test(book, 756, 300, book.rows[2].top, 0, true).action == Action::Activate);
    for (int i = 4; i < 9; ++i) book.rows[i].disabled = true;
    assert(hit_test(book, 540, 655, 652, 0, true).index == 9);
    assert(hit_test(book, 400, 655, 652, 0, true).index == 13);
    for (auto &row : book.rows) row.disabled = true;
    assert(hit_test(book, 540, 655, 652, 0, true).action == Action::None);
    const Tabs tabs{5};
    for (int i = 0; i < tabs.count; ++i) {
        const auto hit = hit_test(book, tabs.left(i) + 10, 50, 50, 0, true);
        assert(hit.action == Action::Chapter && hit.index == i);
        assert(hit_test(book, tabs.left(i) - 5, 50, 50, 0, true).action == Action::None);
    }
    for (auto prompt : prompts) {
        const float x = (prompt.left + prompt.right) / 2;
        assert(hit_test(book, x, 839, 839, 66, true).action == prompt.action);
        assert(hit_test(book, x, 839, 839, 0, true).action == Action::None);
        assert(hit_test(book, x, 905, 905, 0, false).action == Action::None);
    }
    StorybookState empty;
    empty.selected = -1;
    empty.layout();
    assert(!empty.selection() && empty.selected_top() == 0);
    assert(hit_test(empty, 400, 480, 480, 0, true).action == Action::None);
}

static void check_choices() {
    SettingDetails options;
    int value = -1, applied = 0;
    assert(!options.can_step(1) && !options.step(-1) && !options.reset());
    assert(options.step_label(-1).empty() && options.step_label(1).empty());
    for (int i = 0; i < 3; ++i) {
        options.add_choice({
            .text = std::to_string(i),
            .isSelected = [&, i] { return value == i; },
            .isDefault = i == 1,
            .apply = [&, i] { ++applied; value = i; },
        });
    }
    // Custom preset, non-wrapping ends, external edits and a single reset.
    assert(!options.can_step(0) && !options.step(2));
    assert(options.step(-1) && value == 2 && !options.can_step(1));
    assert(!options.step(1) && applied == 1);
    value = -1;
    assert(options.step(1) && value == 0 && !options.can_step(-1));
    assert(options.reset() && value == 1 && !options.reset() && applied == 3);
    assert(options.step_label(-1) == "0" && options.step_label(1) == "2");
    value = 2;
    assert(options.step_label(-1) == "1" && options.step_label(1).empty() && !options.can_step(1));
    assert(options.step(-1) && value == 1 && applied == 4);
    // Rebuilding the chapter during an apply must leave no dangling callback.
    options = {};
    options.add_choice({.text = "Rebuild", .apply = [&] { options = {}; }});
    assert(options.step(1) && !options.step(1));
}

static void check_invalidation() {
    Mp6LauncherConfig config{};
    SettingsRuntime runtime;
    SettingsInputs inputs;
    auto changes = [&] { return inputs.observe(config, runtime); };
    assert(changes().rows);
    assert(!changes().rows);
    config.touch.x[3] = 475; // the separate layout editor owns pad positions
    assert(!changes().rows);
    config.touch.visible = 3;
    assert(changes().rows);
    std::strcpy(config.backend, "vulkan");
    assert(changes().rows);
    std::strcpy(config.display, "display 1");
    assert(changes().rows);
    config.masterVolume = 55;
    assert(changes().rows);
    config.aa = 2;
    assert(changes().rows);
    config.cameraEffects = 3;
    assert(changes().rows);
    config.gpuBoost = 2;
    assert(changes().rows && !changes().rows);
    config.bloomChain = 2;
    assert(changes().rows && !changes().rows);
    config.menuMotion = 1;
    assert(changes().rows);
    runtime.recording = true;
    assert(changes().rows);
    runtime.frameThread = true;
    assert(changes().rows);
    runtime.rtAoSupported = true;
    const auto hardware = changes();
    assert(hardware.rows && hardware.pictureOptions);
    assert(!changes().rows);
    config.windowX = 150;
    assert(!changes().rows);
}

int main() {
    for (int hz : {30, 60, 90, 120, 144, 165, 240}) check_refresh(hz);
    check_reversal_and_quiet_motion();
    check_navigation();
    check_pointer();
    check_choices();
    check_invalidation();
}
