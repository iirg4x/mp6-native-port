/* The developer console's RmlUi view. It holds no state: everything lives in
 * src/gx/console/console_core.c (include/mp6_console.h); this mirrors it into
 * a document and passes typed lines to mp6_console_exec().
 *
 * The document is a bottom input bar with a `> ` prompt, an autocomplete popup
 * above it and, on the second toggle press, a scrollback page. Stat panels are
 * overlays (overlay.cpp) so they stay visible while playing.
 *
 * RmlUi rather than ImGui because it has a working text field that raises the
 * Android soft keyboard, and Aurora already arbitrates
 * events between the two. */
#pragma once

#include "document.hpp"

#include <RmlUi/Config/Config.h>

namespace mp6::ui {

/* Lays out one panel record block (the T/G/C/R/M/N grammar in mp6_console.h)
 * under `parent`. Shared with overlay.cpp so panel styling is defined once.
 * Numeric cells are fixed-width and right-aligned, because res/fonts has no
 * monospace face. */
void build_stat_records(Rml::Element *parent, const char *records) noexcept;

class Console : public Document {
public:
    Console();

    void update() override;
    void show() override;
    void hide(bool close) override;
    bool focus() override;

protected:
    bool handle_nav_command(Rml::Event &event, NavCommand cmd) override;

private:
    /* The completion popup. Every one of these consults
     * mp6_console_complete(); this class stores only which row is highlighted
     * and which line the current list was built for. */
    bool handle_console_key(Rml::Event &event); /* true = consumed */
    void refresh_completions(bool force);
    void move_completion(int delta);
    bool apply_completion();
    void hide_completions();

    void refresh_output();
    void submit_line();
    void recall_history(int direction);
    void scroll_output(float pages);
    bool output_at_bottom() const;

    Rml::Element *mRoot = nullptr;
    Rml::Element *mLogPage = nullptr;
    Rml::Element *mOutput = nullptr;
    Rml::Element *mPopup = nullptr;
    Rml::ElementFormControlInput *mInput = nullptr;

    int  mSeenLogTotal = -1;
    int  mSeenBar = -1;            /* the bar state this view last applied */
    int  mPendingFocusFrames = 0;
    int  mHistoryCursor = -1;      /* -1 = editing a fresh line */
    bool mSwallowNextText = false; /* the toggle key's own character (see the ctor) */
    int  mPinOutputFrames = 0;     /* re-pin the scrollback to the tail, post-layout */

    Rml::String mAcLine;           /* the line the popup was last built for */
    int  mAcShown = 0;
    int  mAcSel = 0;
    int  mAcTokenStart = 0;
    bool mAcDismissed = false;     /* Esc closed it; re-arms when the line changes */
    bool mPendingCompletion = false;
    std::vector<Rml::String> mAcMatch;
};

} // namespace mp6::ui
