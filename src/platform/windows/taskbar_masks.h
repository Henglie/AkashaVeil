// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "core/model.h"
#include <memory>
#include <vector>

namespace av {

// The controller owns the selection. Presentation pumps and UIA run off its UI thread.
class TaskbarMasks {
public:
    enum class Notice { none, active, unavailable, lost };
    TaskbarMasks();
    ~TaskbarMasks();
    TaskbarMasks(const TaskbarMasks&) = delete;
    TaskbarMasks& operator=(const TaskbarMasks&) = delete;

    bool request(const std::vector<Window>& targets);
    bool includes(const Window& target) const;
    void clear(const std::vector<Window>& targets);
    void reset();
    bool idle() const;
    Notice tick();
private:
    struct State;
    std::unique_ptr<State> state_;
};
} // namespace av
