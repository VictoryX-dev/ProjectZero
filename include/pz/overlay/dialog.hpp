// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The modal dialogs of the in-game overlay (the console game UI's message and error dialogs): the model
// (plain C++, no Dear ImGui, no D3D12). A queue of dialogs, the first one shown, a selected button, and the
// rule that a dialog ends only when a person chose a button (or it was withdrawn).
//
// Keys: Left / Up and Right / Down move the selection, Enter chooses the selected button, Escape chooses the
// dialog's cancel button. Nothing else ends a dialog; a dialog is never answered on anyone's behalf.

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <vector>

#include "pz/overlay/quick_settings.hpp"

namespace pz::overlay {

struct DialogSpec {
    std::uint64_t id{0};
    std::string title{};
    std::string text{};
    std::vector<std::string> buttons{};  // 1..3, none empty
    std::uint32_t default_button{0};
    std::uint32_t cancel_button{0};
};

struct DialogChoice {
    std::uint64_t id{0};
    std::uint32_t button{0};
};

class DialogQueue {
public:
    static constexpr std::size_t kMaxQueued = 8;  // shown and waiting together
    static constexpr std::size_t kMaxButtons = 3;

    // False (nothing queued) for a dialog with no or too many buttons, an empty label, an out-of-range
    // default / cancel button, a duplicate id, or when kMaxQueued dialogs are already there.
    [[nodiscard]] bool push(DialogSpec spec);
    // Removes the dialog `id`, shown or waiting. True if it was there.
    bool withdraw(std::uint64_t id);

    [[nodiscard]] bool active() const noexcept { return !queue_.empty(); }
    [[nodiscard]] const DialogSpec* current() const noexcept { return queue_.empty() ? nullptr : &queue_.front(); }
    [[nodiscard]] std::size_t selected() const noexcept { return selected_; }
    [[nodiscard]] std::size_t waiting() const noexcept { return queue_.empty() ? 0u : queue_.size() - 1u; }

    // One key press. The choice when it ended the shown dialog (the next one, if any, is then shown with
    // its default button selected).
    [[nodiscard]] std::optional<DialogChoice> handle_key(QuickSettingsKey key);

private:
    void select_default() noexcept;

    std::deque<DialogSpec> queue_{};
    std::size_t selected_{0};
};

}  // namespace pz::overlay
