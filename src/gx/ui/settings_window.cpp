/* Adapted from mariopartyrd/partyboard (unlicensed upstream; see docs/PARTYBOARD_PROVENANCE.md).
 * Credit: TwilitRealm. */
// Window lifecycle, interaction, invalidation and the adapter from live
// controls to a printed spread. The setting definitions live in settings.cpp.
#include "settings.hpp"
#include "pane.hpp"
#include "storybook_controls.hpp"
#include "storybook_view.hpp"
#include "ui.hpp"
#include "../../audio/menu_sfx.hpp"

#include "mp6_console.h"
#include "mp6_frame_thread.h"
#include "mp6_freecam.h"
#include "mp6_perf.h"
#include "mp6_savestate.h"
#include <aurora/aurora.h>
#include <algorithm>
#include <array>
#include <fmt/format.h>
#include <utility>

// UI resources and window lifetimes are host-owned across game saves.
#include "mp6_host_section.h"

namespace mp6::ui {
namespace {
float settings_font_pixels(Rml::Vector2i size, float dpi)
{
    // Rasterize at the physical viewport size, including platform density.
    return std::clamp(std::max(18.f * dpi, std::min(size.x / 48.f, size.y / 26.f)),
                      16.f, std::max(16.f, size.x / 42.f));
}
} // namespace

const std::array<SettingsWindow::Chapter, kSettingsChapterCount> SettingsWindow::chapters{{
    {"Picture", &SettingsWindow::build_picture},
    {"Sound", &SettingsWindow::build_sound},
    {"Controls", &SettingsWindow::build_controls},
    {"Game", &SettingsWindow::build_game},
    {"Extras", &SettingsWindow::build_extras},
}};

SettingsWindow::SettingsWindow(bool prelaunch, int initialTab, bool inGame)
    : Window(true), mPrelaunch(prelaunch), mInGame(inGame)
{
    mSeenSavestateGen = mp6_savestate_ui_generation();
    mSuppressNavFallback = prelaunch;
    // Prewarm the hidden document using the actual viewport and density.
    update_layout();
    build_shell();
    for (int i = 0; i < kSettingsChapterCount; ++i) {
        add_tab(chapters[i].title, [this, i](Rml::Element *content) {
            mChapterIndex = i;
            mList = &add_child<Pane>(content);
            (this->*chapters[i].build)(*mList);
            mFocusPending = mSpreadDirty = true;
        });
    }
    if (initialTab > 0 && initialTab < kSettingsChapterCount)
        set_active_tab(initialTab);
    // Populate values, availability and step labels before the first hidden
    // paint. An empty set of values would invalidate the ink on first focus.
    if (mList)
        mList->update();
    if (mInGame)
        mDocument->UpdateDocument();
}

void SettingsWindow::build_shell()
{
    // Rml owns focus, accessibility and the actual setting callbacks. The
    // native element is the single painter for the book and live photograph.
    static Rml::ElementInstancerGeneric<StorybookView> instancer;
    Rml::Factory::RegisterElementInstancer("storybook-view", &instancer);
    mRoot->SetClass("storybook", true);
    mRoot->SetClass("native-storybook", true);
    mRoot->SetAttribute("data-full-window-ui", "");
    mStorybook = static_cast<StorybookView *>(append(mRoot, "storybook-view"));

    listen(mStorybook, Rml::EventId::Mousedown, [this](Rml::Event &event) {
        if (visible() && event.GetParameter<int>("button", 0) == 0 && mList)
            mList->focus(); // clicking paper keeps keyboard focus on a control
    });
    listen(mStorybook, Rml::EventId::Mousemove, [this](Rml::Event &e) { storybook_pointer(e, false); });
    listen(mStorybook, Rml::EventId::Click, [this](Rml::Event &e) { storybook_pointer(e, true); });
    listen(mRoot, Rml::EventId::Keydown, [this](Rml::Event &e) { storybook_key(e); }, true);
}

void SettingsWindow::change_chapter(int direction)
{
    if (!mStorybook->turning())
        set_active_tab((mChapterIndex + direction + kSettingsChapterCount) % kSettingsChapterCount);
}

void SettingsWindow::storybook_key(Rml::Event &event)
{
    if (!visible()) return;
    const auto command = map_nav_event(event);
    if (mStorybook->handing_off() && command != NavCommand::Cancel && command != NavCommand::Menu) {
        event.StopImmediatePropagation();
        return;
    }
    if (event.GetParameter<int>("ctrl_key", 0) || event.GetParameter<int>("alt_key", 0) ||
        event.GetParameter<int>("meta_key", 0))
        return;
    const auto key = event.GetParameter<int>("key_identifier", Rml::Input::KI_UNKNOWN);
    if (key == Rml::Input::KI_Q || key == Rml::Input::KI_E) {
        change_chapter(key == Rml::Input::KI_Q ? -1 : 1);
        event.StopPropagation();
    } else if (key == Rml::Input::KI_DELETE || key == Rml::Input::KI_X) {
        reset_focused_row(); // controller X arrives as Delete
        event.StopPropagation();
    }
}

void SettingsWindow::prepare_for_launcher()
{
    mLauncherState = LauncherState::Waiting;
    mDocument->UpdateDocument();
}

bool SettingsWindow::can_resume() const
{
    // A content picker over Settings must return to Settings. Once the
    // player has backed out, dialogs on the welcome page return there.
    return mLauncherState != LauncherState::Waiting && Window::can_resume();
}

void SettingsWindow::turn_from_launcher(const StorybookView &source)
{
    if (mPrelaunch && !mInGame) {
        if (mLauncherState == LauncherState::Waiting)
            mLauncherState = LauncherState::Active;
        mStorybook->turn_from(source);
    }
}

void SettingsWindow::show()
{
    const bool wasVisible = visible();
    if (!wasVisible && mInGame)
        audio::play_menu_sound(audio::MenuSound::Accept);
    mClosing = mPendingClose = false;
    mRoot->SetClass("book-closing", false);
    Window::show();
    // Launcher -> Settings changes the spread in an already-open book.
    if (!wasVisible)
        mStorybook->enter(cfg().menuMotion != 0 && (!mPrelaunch || mInGame));
    mFocusPending = mSpreadDirty = true;
}

bool SettingsWindow::visible() const
{
    return !mClosing && presenting();
}

void SettingsWindow::hide(bool close)
{
    if (mClosing) {
        mPendingClose = mPendingClose || close;
        return;
    }
    if (presenting())
        audio::play_menu_sound(audio::MenuSound::Cancel);
    mFocusPending = false;
    const bool animate = presenting() && (!mPrelaunch || mInGame) && cfg().menuMotion != 0;
    mStorybook->leave(animate);
    if (!animate) {
        Window::hide(close);
        return;
    }

    // Release input now. The document survives until update() finishes the
    // exit, so a second press can reverse from the exact current pose.
    mClosing = true;
    mPendingClose = close;
    mRoot->SetClass("book-closing", true);
}

bool SettingsWindow::handle_nav_command(Rml::Event &event, NavCommand cmd)
{
    if (cmd == NavCommand::Cancel) {
        request_close();
        return true;
    }
    // A read-only entry consumes Confirm so focus stays on that entry.
    if ((cmd == NavCommand::Left || cmd == NavCommand::Right || cmd == NavCommand::Confirm) &&
        event.GetTargetElement()->Closest("pane.settings-list"))
        return true;
    return Window::handle_nav_command(event, cmd);
}

bool SettingsWindow::focus_content()
{
    if (!mList || !mList->focus()) return false;
    mSpreadDirty = true;
    return true;
}

SettingsRuntime SettingsWindow::runtime() const
{
    SettingsRuntime values;
    values.hdrSupported = aurora_hdr_supported() != 0;
#if defined(_WIN32) && !defined(MP6_SETTINGS_TOUCH_QA)
    values.rtShadowsSupported = aurora_rt_shadows_supported();
    values.rtAoSupported = aurora_rt_ao_supported();
#endif
    values.freecam = mInGame && mp6_freecam_enabled();
    return values;
}

bool SettingsWindow::update_layout()
{
    auto *context = mDocument->GetContext();
    const auto size = context->GetDimensions();
    const float dpi = context->GetDensityIndependentPixelRatio();
    const Insets previous = mBodyPadding;
    update_safe_area();
    if (size == mViewport && dpi == mDensity)
        return !(previous == mBodyPadding);

    mViewport = size;
    mDensity = dpi;
    const float fontPx = settings_font_pixels(size, dpi);
    if (fontPx != mFontPixels) {
        mFontPixels = fontPx;
        mRoot->SetProperty("font-size", fmt::format("{}px", fontPx));
    }
    return true;
}

void SettingsWindow::update()
{
    // The in-game document stays on the stack between visits.
    if (!presenting()) return;
    const auto changes = mInputs.observe(cfg(), runtime());
    const bool layoutChanged = update_layout();
    if (changes.pictureOptions && mChapterIndex == kSettingsTabVideo)
        refresh_active_tab();
    if (mInGame && visible()) {
        const auto generation = mp6_savestate_ui_generation();
        if (generation != mSeenSavestateGen) {
            mSeenSavestateGen = generation;
            if (mChapterIndex == kSettingsTabGame)
                refresh_active_tab();
        }
    }
    if (mList && changes.rows) {
        // External changes can replace a live option list or disable the
        // previously focused control, even between visits to the same book.
        mList->refresh_details();
        if (const auto *selected = mList->focused_row(); selected && selected->disabled())
            mFocusPending = true;
    }
    if (mFocusPending && visible()) {
        // Rebuild layout before restoring focus. The pane preserves an existing
        // enabled selection and otherwise chooses its first enabled control.
        mFocusPending = false;
        mDocument->UpdateDocument();
        focus_content();
    }
    if (mList) {
        const int focused = std::max(0, mList->focused_index());
        const bool reprint = mSpreadDirty || changes.rows || focused != mStorybook->state().selected;
        if (reprint || layoutChanged)
            mList->update();
        if (reprint)
            update_storybook();
    }
    Document::update();
    if (mClosing && mStorybook->exit_finished()) {
        Window::hide(mPendingClose);
        mClosing = false;
        mRoot->SetClass("book-closing", false);
    }
}

void SettingsWindow::update_storybook()
{
    StorybookState state;
    state.chapter = chapters[mChapterIndex].title;
    state.chapterIndex = mChapterIndex;
    state.motion = cfg().menuMotion != 0;
    state.inGame = mInGame;
    state.selected = std::max(0, mList->focused_index());
    for (const auto &chapter : chapters)
        state.chapters.emplace_back(chapter.title);
    const auto &details = mList->details();
    state.description = details.description().empty() ? "Choose an option to make it your party."
                                                      : details.description();

    // Each component supplies one complete row. Keep no DOM pointers or
    // parallel arrays across tab rebuilds, focus changes or a page turn.
    state.rows.reserve(mList->control_count());
    for (size_t i = 0; i < mList->control_count(); ++i) {
        auto *control = mList->control_at(i);
        auto *element = control->root();
        auto &row = state.rows.emplace_back();
        row.label = element->GetAttribute<Rml::String>("data-title", "");
        if (row.label == "Preset") row.label = "Picture Preset";
        row.group = element->GetAttribute<Rml::String>("data-group", "");
        row.disabled = element->IsPseudoClassSet("disabled");
        row.restart = element->HasAttribute("data-restart");
        if (auto *option = dynamic_cast<SelectButton *>(control)) {
            row.value = option->value_label();
            row.adjustable = !element->HasAttribute("data-info");
            row.canLeft = element->GetAttribute<bool>("data-can-left", true);
            row.canRight = element->GetAttribute<bool>("data-can-right", true);
            row.modified = option->modified();
        }
    }
    if (auto *row = mList->focused_row()) {
        state.before = row->step_label(-1);
        state.after = row->step_label(1);
        // The neighbouring choices use the same short labels as the left page.
        state.before = state.before.substr(0, state.before.find(" ("));
        state.after = state.after.substr(0, state.after.find(" ("));
        state.canReset = !row->disabled() && row->modified();
    }
    mSpreadDirty = false;
    mStorybook->set_state(std::move(state));
}

void SettingsWindow::storybook_pointer(Rml::Event &event, bool click)
{
    using storybook_controls::Action;
    if (!visible() || !mList || mStorybook->turning() || mStorybook->entering()) return;

    // Resolve against the spread actually printed, never a new, unprinted
    // chapter whose row indices happen to overlap the previous chapter.
    const auto &book = mStorybook->state();
    if (book.chapterIndex != mChapterIndex || book.rows.size() != mList->control_count()) return;
    const auto p = mStorybook->design_point(event.GetParameter<float>("mouse_x", -100),
                                            event.GetParameter<float>("mouse_y", -100));
    const auto hit = storybook_controls::hit_test(book, p.x, p.y, StorybookView::unwarp_y(p.x, p.y),
                                                  mStorybook->footer_lift(), click);
    switch (hit.action) {
    case Action::None: return;
    case Action::Chapter: set_active_tab(hit.index); return;
    case Action::Choose: mList->activate_focused(); return;
    case Action::Reset: reset_focused_row(); return;
    case Action::Back: request_close(); return;
    case Action::Previous: change_chapter(-1); return;
    case Action::Next: change_chapter(1); return;
    case Action::Focus:
    case Action::Activate:
    case Action::StepLeft:
    case Action::StepRight:
        break;
    }

    auto *control = mList->control_at(size_t(hit.index));
    if (!control || control->disabled()) return;
    if (mList->focused_index() != hit.index && !control->focus()) return;
    if (hit.action == Action::Focus) return;
    if (hit.action == Action::Activate) {
        mList->activate_focused();
    } else if (auto *option = dynamic_cast<SelectButton *>(control)) {
        option->step(hit.action == Action::StepLeft ? -1 : 1);
    }
}

void SettingsWindow::reset_focused_row()
{
    auto *row = mList ? mList->focused_row() : nullptr;
    if (!row || row->disabled() || !row->modified() || !row->reset()) return;
    audio::play_menu_sound(audio::MenuSound::Confirm);
    // Each row applies and saves through its normal callback, exactly once.
    mSpreadDirty = true;
}

bool SettingsWindow::consume_close_request()
{
    if (mLauncherState == LauncherState::Active) {
        mLauncherState = LauncherState::Waiting;
        hide(false);
        show_top_document();
        return true;
    }
    // In-game Settings stays on the stack with its selection and cached pages.
    if (!mInGame) return false;
    hide(false);
    return true;
}

} // namespace mp6::ui
