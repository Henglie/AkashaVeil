// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "core/model.h"
#include <memory>
#include <vector>

namespace av {

// The UI thread owns the presentation windows. Only the shell lookup is asynchronous.
class TaskbarMasks {
public:
    enum class Notice { none, choose, active, unavailable, lost };
    TaskbarMasks();
    ~TaskbarMasks();
    TaskbarMasks(const TaskbarMasks&) = delete;
    TaskbarMasks& operator=(const TaskbarMasks&) = delete;

    bool pick(const Window& process);
    // Ambiguous matches need an explicit menu choice. Indexes refer to
    // this frozen list, and the chosen ID is rechecked on a fresh snapshot.
    std::vector<std::wstring> choices() const;
    void choose(std::size_t index);
    void cancel_pick();
    void clear(const std::vector<Window>& targets);
    void reset();
    bool idle() const;
    Notice tick();
private:
    struct State;
    std::unique_ptr<State> state_;
};
} // namespace av
