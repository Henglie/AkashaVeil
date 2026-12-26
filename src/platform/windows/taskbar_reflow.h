// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <windows.h>
#include <algorithm>
#include <climits>
#include <cstdint>
#include <vector>

namespace av {
struct TaskbarLayout {
    RECT group{};       // Start through the last visible app, in physical screen pixels.
    LONG left_limit{};  // Free space ends at fixed controls (widgets, tray, etc.).
    LONG right_limit{};
    bool centered{};
};

struct TaskbarSlice {
    LONG source, destination, width;
};

// Copy unscaled runs of the shell surface around all removed buttons in one pass.
// The two outer runs extend into the adjacent empty taskbar background. Their
// total width exactly fills the old group, even when the last app is removed.
inline std::vector<TaskbarSlice> taskbar_slices(const TaskbarLayout& layout, std::vector<RECT> cuts) {
    const auto& group = layout.group;
    if (cuts.empty() || group.left >= group.right || group.top >= group.bottom ||
        std::int64_t(group.right) - group.left > LONG_MAX) return {};
    std::sort(cuts.begin(), cuts.end(), [](const RECT& a, const RECT& b) { return a.left < b.left; });
    LONG removed = 0, previous = group.left;
    for (const auto& cut : cuts) {
        if (cut.left < previous || cut.right <= cut.left || cut.right > group.right ||
            cut.top != group.top || cut.bottom != group.bottom) return {};
        previous = cut.right;
        removed += cut.right - cut.left;
    }
    const LONG shift = layout.centered ? removed / 2 : 0;
    if (std::int64_t(group.left) - layout.left_limit < shift ||
        std::int64_t(layout.right_limit) - group.right < removed - shift) return {};
    LONG source = group.left - shift, destination = group.left;
    const LONG end = group.right + (removed - shift);

    std::vector<TaskbarSlice> result;
    auto append = [&](LONG right) {
        if (right > source) result.push_back({source, destination, right - source});
        destination += right - source;
    };
    for (const auto& cut : cuts) {
        append(cut.left);
        source = cut.right;
    }
    append(end);
    return result;
}
} // namespace av
