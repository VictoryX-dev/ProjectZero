// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/overlay/dialog.hpp"

#include <algorithm>
#include <utility>

namespace pz::overlay {

bool DialogQueue::push(DialogSpec spec) {
    if (spec.buttons.empty() || spec.buttons.size() > kMaxButtons || queue_.size() >= kMaxQueued ||
        spec.default_button >= spec.buttons.size() || spec.cancel_button >= spec.buttons.size()) {
        return false;
    }
    for (const std::string& b : spec.buttons) {
        if (b.empty()) return false;
    }
    for (const DialogSpec& d : queue_) {
        if (d.id == spec.id) return false;
    }
    const bool first = queue_.empty();
    queue_.push_back(std::move(spec));
    if (first) select_default();
    return true;
}

bool DialogQueue::withdraw(std::uint64_t id) {
    for (auto it = queue_.begin(); it != queue_.end(); ++it) {
        if (it->id == id) {
            const bool shown = it == queue_.begin();
            queue_.erase(it);
            if (shown) select_default();
            return true;
        }
    }
    return false;
}

void DialogQueue::select_default() noexcept {
    selected_ = queue_.empty() ? 0u : queue_.front().default_button;
}

std::optional<DialogChoice> DialogQueue::handle_key(QuickSettingsKey key) {
    if (queue_.empty()) return std::nullopt;
    const DialogSpec& d = queue_.front();
    const std::size_t n = d.buttons.size();
    switch (key) {
        case QuickSettingsKey::Left:
        case QuickSettingsKey::Up:
            if (selected_ > 0) --selected_;
            return std::nullopt;
        case QuickSettingsKey::Right:
        case QuickSettingsKey::Down:
            if (selected_ + 1 < n) ++selected_;
            return std::nullopt;
        case QuickSettingsKey::Enter:
        case QuickSettingsKey::Escape: {
            const DialogChoice choice{d.id, key == QuickSettingsKey::Enter ? static_cast<std::uint32_t>(selected_)
                                                                           : d.cancel_button};
            queue_.pop_front();
            select_default();
            return choice;
        }
    }
    return std::nullopt;
}

}  // namespace pz::overlay
