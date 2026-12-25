#pragma once

#include "storybook_geometry.hpp"
#include "storybook_state.hpp"
#include <algorithm>
#include <optional>
#include <utility>

namespace mp6::ui {

// Values for one display frame. All layers use the same timestamp, including
// the book, its printed spread, the two hosts and the live photo's frame.
struct StorybookPose {
    float sky = 1, book = 1, leftHost = 1, rightHost = 1;
    float turn = 1, selection = 1, value = 1, tab = 1;
    float cursor = 0;
    std::optional<float> chapterTime;

    bool ink_settled() const { return selection == 1 && value == 1; }
    float chapter_offset(int index) const {
        return chapterTime ? storybook_geometry::chapter_tab_offset(*chapterTime, index) : 0;
    }
    bool tabs_settled() const { return tab == 1 && !chapterTime; }
};

// This is the only owner of transition state. Callers supply monotonic seconds,
// never game ticks or a predicted display time. Sampling is side-effect free.
class StorybookMotion {
public:
    static constexpr double introOutroTimeScale = 2.0;
    static constexpr double entranceDuration = .68 * introOutroTimeScale;
    static constexpr double exitDuration = .40 * introOutroTimeScale;
    static constexpr double turnDuration = .28;
    static constexpr double interactiveAt = .30 * introOutroTimeScale;

    const StorybookState &state() const { return mState; }
    const StorybookState &previous() const { return mPrevious; }
    bool initialized() const { return mRevision != 0; }
    std::size_t revision() const { return mRevision; }
    std::size_t chapter_labels_revision() const { return mChapterLabelsRevision; }
    bool opening() const { return mPresentation.opening; }
    bool forward() const { return mForward; }
    double progress(double now) const {
        return mPresentation.progress(now, entranceDuration, exitDuration);
    }
    void spring_chapters(bool motion, double now) { mChapters.start(motion, now); }
    void enter(bool motion, double now) {
        const bool fresh = !mPresentation.started || progress(now) == 0;
        mPresentation.target(true, motion, now, entranceDuration, exitDuration);
        if (fresh)
            spring_chapters(motion, now + .26);
    }
    void leave(bool motion, double now) {
        mPresentation.target(false, motion, now, entranceDuration, exitDuration);
    }
    bool exit_finished(double now) const {
        return !opening() && (!mState.motion || progress(now) == 0);
    }
    bool entering(double now) const {
        return mState.motion && opening() && progress(now) * entranceDuration < interactiveAt;
    }
    bool turning(double now) const {
        return mState.motion && mTurn.phase(now, turnDuration) < 1;
    }
    bool handing_off(double now) const {
        return mPendingHandoff || (mHandoff && turning(now));
    }
    void turn_from(const StorybookMotion &source) {
        // The launcher hands over its print only. Start the turn when Settings
        // supplies its first spread, after its real controls have been built.
        mPendingHandoff = source.initialized();
        if (mPendingHandoff)
            mPrevious = source.state();
    }

    void set_state(StorybookState next, double now) {
        next.layout();
        if (!mPendingHandoff && initialized() && next == mState)
            return;

        const bool chapter = initialized() && next.chapterIndex != mState.chapterIndex;
        const bool page = initialized() && next.page_of(next.selected) != mState.page_of(mState.selected);
        if (next.chapters != mState.chapters)
            ++mChapterLabelsRevision;
        if (mPendingHandoff) {
            mForward = mHandoff = true;
            mPendingHandoff = false;
            mTurn.start(next.motion, now);
            spring_chapters(next.motion, now);
            mTab = {};
            mSelection = {};
            mValue = {};
        } else if (chapter || page) {
            mForward = chapter ? next.chapterIndex > mState.chapterIndex : next.selected > mState.selected;
            mPrevious = std::move(mState);
            mHandoff = false;
            mTurn.start(next.motion, now);
            mTab.start(next.motion && chapter, now);
            mSelection = {};
            mValue = {};
        } else if (initialized() && next.selected != mState.selected) {
            // Retarget from the current position even during key repeat.
            mSelectionFrom = cursor(selection_phase(now));
            mSelection.start(next.motion, now);
            mValue = {};
        } else if (next.selection() && mState.selection() &&
                   next.selection()->value != mState.selection()->value) {
            mValue.start(next.motion, now);
        }

        // Re-enabling motion must never resume an abandoned transition.
        if (!next.motion) {
            if (mPresentation.started)
                mPresentation.target(opening(), false, now, entranceDuration, exitDuration);
            mTurn = mTab = mSelection = mValue = mChapters = {};
        }
        mState = std::move(next);
        ++mRevision;
    }

    StorybookPose sample(double now) const {
        StorybookPose pose;
        pose.cursor = mState.selected_top();
        if (!mState.motion) {
            if (!opening())
                pose.sky = pose.book = pose.leftHost = pose.rightHost = 0;
            return pose;
        }

        // The original stagger and overall duration stay fixed. Smoothstep
        // brings each large surface up to speed from rest and lands it gently.
        const double elapsed = progress(now) * entranceDuration / introOutroTimeScale;
        auto reveal = [elapsed](double delay, double duration) {
            return float(std::clamp((elapsed - delay) / duration, 0., 1.));
        };
        pose.sky = smooth(reveal(0, .16));
        pose.book = smooth(reveal(.08, .22));
        pose.leftHost = storybook_geometry::host_spring(reveal(.29, .26));
        pose.rightHost = storybook_geometry::host_spring(reveal(.40, .26));
        pose.turn = smooth(mTurn.phase(now, turnDuration));
        pose.selection = selection_phase(now);
        pose.cursor = cursor(pose.selection);
        pose.value = mValue.phase(now, .24);
        pose.tab = mTab.phase(now, storybook_geometry::chapter_duration);
        const int last = std::max(0, int(mState.chapters.size()) - 1);
        const double settled = storybook_geometry::chapter_duration + last * storybook_geometry::chapter_stagger;
        if (mChapters.startTime && now - *mChapters.startTime < settled)
            pose.chapterTime = float(now - *mChapters.startTime);
        return pose;
    }

private:
    struct Animation {
        std::optional<double> startTime;
        void start(bool enabled, double now) {
            if (enabled)
                startTime = now;
            else
                startTime.reset();
        }
        float phase(double now, double duration) const {
            return startTime ? float(std::clamp((now - *startTime) / duration, 0., 1.)) : 1.f;
        }
    };
    static float smooth(float v) { return v * v * (3 - 2 * v); }
    float selection_phase(double now) const { return mSelection.phase(now, .19); }
    float cursor(float phase) const {
        const float rest = 1 - phase;
        return mState.selected_top() + (mSelectionFrom - mState.selected_top()) * rest * rest * rest;
    }

    StorybookState mState, mPrevious;
    std::size_t mRevision = 0, mChapterLabelsRevision = 0;
    storybook_geometry::BookTransition mPresentation;
    Animation mTurn, mTab, mSelection, mValue, mChapters;
    float mSelectionFrom = 0;
    bool mForward = true, mPendingHandoff = false, mHandoff = false;
};

} // namespace mp6::ui
