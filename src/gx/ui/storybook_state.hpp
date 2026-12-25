#pragma once

// Value types shared by the launcher and Settings. They contain no Rml handles,
// so page turns can keep a complete spread after its controls are destroyed.
#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

namespace mp6::ui {

struct StorybookRow {
    std::string label, value;
    bool adjustable = false, disabled = false, canLeft = true, canRight = true;
    bool modified = false; // differs from its default: the right page says so
    bool restart = false;  // only takes effect after a restart
    std::string group;     // printed as a ruled heading above the group's first row
    float top = 0;                    // set by StorybookState::layout
    bool operator==(const StorybookRow &) const = default;
};
struct StorybookHeading {
    int page;
    float top;
    std::string title;
    bool operator==(const StorybookHeading &) const = default;
};
struct StorybookState {
    // The left page, in design units. A group heading sits above its first line.
    static constexpr float rowHeight = 73, headingHeight = 42;
    static constexpr float pageTop = 140, pageBottom = 605;
    // Rules run this far either side of a page's centre line (470 left, 1216 right).
    static constexpr float ruleHalf = 270;

    std::vector<StorybookRow> rows;
    std::vector<int> pages; // first row of each page
    std::vector<StorybookHeading> headings;
    std::vector<std::string> chapters;
    std::string chapter = "Picture", description;
    std::string before, after; // what Left and Right would choose on the selected row
    int chapterIndex = 0, selected = 0;
    bool motion = true, inGame = false;
    bool launcher = false, linked = false, wordmark = false;
    bool canReset = false; // the selected row can go back to its default
    std::string version;
    bool operator==(const StorybookState &) const = default;

    const StorybookRow *selection() const {
        return selected >= 0 && selected < int(rows.size()) ? &rows[std::size_t(selected)] : nullptr;
    }
    int page_of(int row) const {
        int page = 0;
        while (page + 1 < int(pages.size()) && pages[std::size_t(page) + 1] <= row)
            ++page;
        return page;
    }
    int page_begin(int page) const { return pages.empty() ? 0 : pages[std::size_t(page)]; }
    int page_end(int page) const {
        return page + 1 < int(pages.size()) ? pages[std::size_t(page) + 1] : int(rows.size());
    }
    float selected_top() const {
        const auto *row = selection();
        return row ? row->top : 0;
    }
    // Fill the pages top to bottom. A heading opens each group and each page;
    // a group moves to the next page rather than being split.
    void layout() {
        pages.clear();
        headings.clear();
        selected = std::clamp(selected, 0, std::max(0, int(rows.size()) - 1));
        if (launcher) {
            // The welcome spread uses a wider rhythm and animates in row units.
            for (std::size_t i = 0; i < rows.size(); ++i)
                rows[i].top = float(i);
            return;
        }
        float y = pageBottom;
        for (std::size_t i = 0; i < rows.size(); ++i) {
            auto &row = rows[i];
            const bool opens = i == 0 || row.group != rows[i - 1].group;
            const float height = rowHeight;
            bool heading = opens && !row.group.empty();
            float need = height + (heading ? headingHeight : 0);
            if (heading) {
                // Keep the whole group together when a page can hold it; a longer
                // one at least keeps two rows under its heading.
                float group = need;
                for (std::size_t j = i + 1; j < rows.size() && rows[j].group == row.group; ++j)
                    group += rowHeight;
                need = group <= pageBottom - pageTop ? group : std::min(group, need + rowHeight);
            }
            if (i == 0 || y + need > pageBottom) {
                pages.push_back(int(i));
                y = pageTop;
                heading = !row.group.empty();
            }
            if (heading) {
                headings.push_back({int(pages.size()) - 1, y, row.group});
                y += headingHeight;
            }
            row.top = y;
            y += height;
        }
    }
};

} // namespace mp6::ui
