/* Adapted from mariopartyrd/partyboard (unlicensed upstream; see docs/PARTYBOARD_PROVENANCE.md).
 * Credit: TwilitRealm. */
// Credits: TwilitRealm

#pragma once
#include "window.hpp"
#include "settings_inputs.hpp"
#include <array>

namespace mp6::ui {

/* Controls is the touch controller on Android and the keyboard keys elsewhere.
 * Save states remain in Game. */
inline constexpr int kSettingsTabVideo = 0;
inline constexpr int kSettingsTabAudio = 1;
inline constexpr int kSettingsTabControls = 2;
inline constexpr int kSettingsTabGame = 3;
inline constexpr int kSettingsTabMods = 4;
inline constexpr int kSettingsChapterCount = 5;
inline constexpr int kSettingsTabAdvanced = kSettingsTabMods;
class Pane;
class StorybookView;

class SettingsWindow : public Window {
public:
    /* inGame adds save-state actions, enables live game-only settings and
     * hides instead of destroying the persistent menu on Back. */
    SettingsWindow(bool prelaunch = false, int initialTab = 0, bool inGame = false);
    static void preload_resources();
    void prepare_for_launcher();
    void prepare_for_game();
    void turn_from_launcher(const StorybookView& source);

    void update() override;
    void show() override;
    void hide(bool close) override;
    bool visible() const override;
    bool can_resume() const override;
    // A closing book still needs display frames after it releases input.
    bool presenting() const { return Window::visible(); }
    bool focus_content();

protected:
    StorybookView *mStorybook = nullptr; // element owned by the document

private:
    using ChapterBuilder = void (SettingsWindow::*)(Pane &);
    struct Chapter {
        const char *title;
        ChapterBuilder build;
    };
    static const std::array<Chapter, kSettingsChapterCount> chapters;

    void build_shell();
    void build_picture(Pane &list);
    void build_sound(Pane &list);
    void build_controls(Pane &list);
    void build_game(Pane &list);
    void build_extras(Pane &list);

    void storybook_pointer(Rml::Event &event, bool click);
    void storybook_key(Rml::Event &event);
    void change_chapter(int direction);
    void reset_focused_row();
    bool handle_nav_command(Rml::Event &event, NavCommand cmd) override;
    bool consume_close_request() override;

    SettingsRuntime runtime() const;
    bool update_layout();
    void update_storybook();

    Pane *mList = nullptr; // owned by Window, replaced on chapter changes
    SettingsInputs mInputs;
    Rml::Vector2i mViewport{-1, -1};
    float mDensity = -1, mFontPixels = -1;
    int mChapterIndex = 0;
    bool mFocusPending = false, mSpreadDirty = true;
    const bool mPrelaunch, mInGame;
    enum class LauncherState { Standalone, Waiting, Active };
    LauncherState mLauncherState = LauncherState::Standalone;
    bool mClosing = false;
    unsigned int mSeenSavestateGen = 0;
};

} // namespace mp6::ui
