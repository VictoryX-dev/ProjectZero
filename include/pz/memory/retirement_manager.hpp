// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/core/types.hpp"
#include "pz/memory/os_memory_interface.hpp"

namespace pz::memory {

enum class CompletionDomainType : std::uint8_t {
    Cpu = 0,
    GraphicsQueue = 1,
    ComputeQueue = 2,
    CopyQueue = 3,
};

struct CompletionDomainTag {};
using CompletionDomainId = core::StrongId<CompletionDomainTag, std::uint32_t>;

struct FenceDependency {
    CompletionDomainId domain{};
    std::uint64_t required_epoch{0};
};

struct RetireHandle {
    std::uint64_t slot{0};
    std::uint64_t generation{0};

    [[nodiscard]] constexpr bool is_valid() const noexcept { return generation != 0; }
    [[nodiscard]] constexpr auto operator<=>(const RetireHandle&) const noexcept = default;
};

class ITimelineProvider {
public:
    virtual ~ITimelineProvider() = default;
    [[nodiscard]] virtual core::Result<std::uint64_t> completed_epoch(
        CompletionDomainId domain) const noexcept = 0;
};

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

class SyntheticTimelineProvider final : public ITimelineProvider {
public:
    SyntheticTimelineProvider() noexcept = default;

    [[nodiscard]] CompletionDomainId register_domain(
        CompletionDomainType type,
        std::uint64_t initial_epoch = 0);

    [[nodiscard]] core::Status advance_domain(
        CompletionDomainId domain,
        std::uint64_t completed_epoch) noexcept;

    [[nodiscard]] core::Result<std::uint64_t> completed_epoch(
        CompletionDomainId domain) const noexcept override;

private:
    struct DomainEntry {
        CompletionDomainType type{CompletionDomainType::Cpu};
        std::uint64_t completed{0};
    };

    mutable ContentionSharedMutex mutex_{};
    std::uint32_t next_id_{1};
    std::unordered_map<std::uint32_t, DomainEntry> domains_{};
};

class RetirementManager {
public:
    explicit RetirementManager(std::shared_ptr<ITimelineProvider> timelines);
    ~RetirementManager() noexcept;

    RetirementManager(const RetirementManager&) = delete;
    RetirementManager& operator=(const RetirementManager&) = delete;

    [[nodiscard]] core::Result<RetireHandle> retire(
        std::uint64_t resource_key,
        std::span<const FenceDependency> dependencies,
        std::move_only_function<void()> reclaim_fn);

    [[nodiscard]] core::Status cancel(RetireHandle handle) noexcept;
    std::size_t poll() noexcept;

    [[nodiscard]] bool is_pending(RetireHandle handle) const noexcept;
    [[nodiscard]] std::size_t pending_count() const noexcept;
    [[nodiscard]] LockContentionSnapshot contention_stats() const noexcept;

private:
    struct RetireSlot {
        std::uint64_t generation{0};
        std::uint64_t resource_key{0};
        bool active{false};
        std::vector<FenceDependency> dependencies{};
        std::move_only_function<void()> reclaim_fn{};
    };

    std::shared_ptr<ITimelineProvider> timelines_{};
    mutable ContentionMutex mutex_{};
    std::vector<RetireSlot> slots_{};
    std::vector<std::uint64_t> free_slots_{};
    std::unordered_set<std::uint64_t> active_keys_{};
    std::size_t pending_count_{0};
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

}  // namespace pz::memory
