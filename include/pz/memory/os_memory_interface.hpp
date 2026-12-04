// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/core/types.hpp"
#include "pz/platform/virtual_memory.hpp"

namespace pz::memory {

enum class OsMemoryOp : std::uint8_t {
    ReservePlaceholderAperture = 0,
    ReserveVirtual,
    CommitVirtual,
    DecommitVirtual,
    ReleaseVirtual,
    SplitPlaceholder,
    CoalescePlaceholders,
    CreateSection,
    CloseSection,
    MapSectionView,
    UnmapSectionView,
    ProtectVirtual,
    Count,
};

struct OsMemoryCallCounts {
    std::array<std::uint64_t, static_cast<std::size_t>(OsMemoryOp::Count)> ops{};

    [[nodiscard]] constexpr std::uint64_t count(OsMemoryOp op) const noexcept {
        const auto idx = static_cast<std::size_t>(op);
        return (idx < ops.size()) ? ops[idx] : 0ULL;
    }

    [[nodiscard]] constexpr std::uint64_t total() const noexcept {
        std::uint64_t sum = 0;
        for (const std::uint64_t c : ops) {
            sum += c;
        }
        return sum;
    }
};

struct LockContentionSnapshot {
    std::uint64_t acquisitions{0};
    std::uint64_t contentions{0};

    constexpr LockContentionSnapshot& operator+=(const LockContentionSnapshot& other) noexcept {
        acquisitions += other.acquisitions;
        contentions += other.contentions;
        return *this;
    }
};

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

class alignas(64) ContentionMutex {
public:
    ContentionMutex() noexcept = default;
    ContentionMutex(const ContentionMutex&) = delete;
    ContentionMutex& operator=(const ContentionMutex&) = delete;

    void lock() {
        acquisitions_.fetch_add(1, std::memory_order_relaxed);
        if (!mutex_.try_lock()) {
            contentions_.fetch_add(1, std::memory_order_relaxed);
            mutex_.lock();
        }
    }

    [[nodiscard]] bool try_lock() {
        if (mutex_.try_lock()) {
            acquisitions_.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        return false;
    }

    void unlock() noexcept { mutex_.unlock(); }

    [[nodiscard]] LockContentionSnapshot snapshot() const noexcept {
        return LockContentionSnapshot{
            .acquisitions = acquisitions_.load(std::memory_order_relaxed),
            .contentions = contentions_.load(std::memory_order_relaxed),
        };
    }

    void reset_stats() noexcept {
        acquisitions_.store(0, std::memory_order_relaxed);
        contentions_.store(0, std::memory_order_relaxed);
    }

private:
    std::mutex mutex_{};
    std::atomic<std::uint64_t> acquisitions_{0};
    std::atomic<std::uint64_t> contentions_{0};
};

class alignas(64) ContentionSharedMutex {
public:
    ContentionSharedMutex() noexcept = default;
    ContentionSharedMutex(const ContentionSharedMutex&) = delete;
    ContentionSharedMutex& operator=(const ContentionSharedMutex&) = delete;

    void lock() {
        acquisitions_.fetch_add(1, std::memory_order_relaxed);
        if (!mutex_.try_lock()) {
            contentions_.fetch_add(1, std::memory_order_relaxed);
            mutex_.lock();
        }
    }

    [[nodiscard]] bool try_lock() {
        if (mutex_.try_lock()) {
            acquisitions_.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        return false;
    }

    void unlock() noexcept { mutex_.unlock(); }

    void lock_shared() {
        acquisitions_.fetch_add(1, std::memory_order_relaxed);
        if (!mutex_.try_lock_shared()) {
            contentions_.fetch_add(1, std::memory_order_relaxed);
            mutex_.lock_shared();
        }
    }

    [[nodiscard]] bool try_lock_shared() {
        if (mutex_.try_lock_shared()) {
            acquisitions_.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        return false;
    }

    void unlock_shared() noexcept { mutex_.unlock_shared(); }

    [[nodiscard]] LockContentionSnapshot snapshot() const noexcept {
        return LockContentionSnapshot{
            .acquisitions = acquisitions_.load(std::memory_order_relaxed),
            .contentions = contentions_.load(std::memory_order_relaxed),
        };
    }

    void reset_stats() noexcept {
        acquisitions_.store(0, std::memory_order_relaxed);
        contentions_.store(0, std::memory_order_relaxed);
    }

private:
    std::shared_mutex mutex_{};
    std::atomic<std::uint64_t> acquisitions_{0};
    std::atomic<std::uint64_t> contentions_{0};
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

class IOsMemoryProvider {
public:
    virtual ~IOsMemoryProvider() = default;

    [[nodiscard]] virtual core::Result<core::HostVirtAddr> reserve_placeholder_aperture(
        core::ByteSize size,
        std::uint64_t alignment = 0) noexcept = 0;

    [[nodiscard]] virtual core::Result<core::HostVirtAddr> reserve_virtual(
        core::ByteSize size,
        std::uint64_t alignment = 0) noexcept = 0;

    [[nodiscard]] virtual core::Status commit_virtual(
        core::HostVirtAddr address,
        core::ByteSize size,
        platform::vm::PageAccess access) noexcept = 0;

    [[nodiscard]] virtual core::Status decommit_virtual(
        core::HostVirtAddr address,
        core::ByteSize size) noexcept = 0;

    [[nodiscard]] virtual core::Status release_virtual(core::HostVirtAddr base) noexcept = 0;

    [[nodiscard]] virtual core::Status split_placeholder(
        core::HostVirtAddr address,
        core::ByteSize size) noexcept = 0;

    [[nodiscard]] virtual core::Status coalesce_placeholders(
        core::HostVirtAddr address,
        core::ByteSize size) noexcept = 0;

    [[nodiscard]] virtual core::Result<void*> create_section(
        core::ByteSize size,
        platform::vm::PageAccess max_access) noexcept = 0;

    [[nodiscard]] virtual core::Status close_section(void* section_handle) noexcept = 0;

    [[nodiscard]] virtual core::Result<core::HostVirtAddr> map_section_view(
        void* section_handle,
        core::HostVirtAddr target_placeholder,
        core::ByteSize section_offset,
        core::ByteSize view_size,
        platform::vm::PageAccess access) noexcept = 0;

    [[nodiscard]] virtual core::Status unmap_section_view_preserve_placeholder(
        core::HostVirtAddr view_base) noexcept = 0;

    [[nodiscard]] virtual core::Result<platform::vm::PageAccess> protect_virtual(
        core::HostVirtAddr address,
        core::ByteSize size,
        platform::vm::PageAccess new_access) noexcept = 0;

    [[nodiscard]] virtual OsMemoryCallCounts call_counts() const noexcept = 0;
    virtual void reset_call_counts() noexcept = 0;
};

class Win32OsMemoryProvider final : public IOsMemoryProvider {
public:
    Win32OsMemoryProvider() noexcept = default;

    [[nodiscard]] core::Result<core::HostVirtAddr> reserve_placeholder_aperture(
        core::ByteSize size,
        std::uint64_t alignment = 0) noexcept override;

    [[nodiscard]] core::Result<core::HostVirtAddr> reserve_virtual(
        core::ByteSize size,
        std::uint64_t alignment = 0) noexcept override;

    [[nodiscard]] core::Status commit_virtual(
        core::HostVirtAddr address,
        core::ByteSize size,
        platform::vm::PageAccess access) noexcept override;

    [[nodiscard]] core::Status decommit_virtual(
        core::HostVirtAddr address,
        core::ByteSize size) noexcept override;

    [[nodiscard]] core::Status release_virtual(core::HostVirtAddr base) noexcept override;

    [[nodiscard]] core::Status split_placeholder(
        core::HostVirtAddr address,
        core::ByteSize size) noexcept override;

    [[nodiscard]] core::Status coalesce_placeholders(
        core::HostVirtAddr address,
        core::ByteSize size) noexcept override;

    [[nodiscard]] core::Result<void*> create_section(
        core::ByteSize size,
        platform::vm::PageAccess max_access) noexcept override;

    [[nodiscard]] core::Status close_section(void* section_handle) noexcept override;

    [[nodiscard]] core::Result<core::HostVirtAddr> map_section_view(
        void* section_handle,
        core::HostVirtAddr target_placeholder,
        core::ByteSize section_offset,
        core::ByteSize view_size,
        platform::vm::PageAccess access) noexcept override;

    [[nodiscard]] core::Status unmap_section_view_preserve_placeholder(
        core::HostVirtAddr view_base) noexcept override;

    [[nodiscard]] core::Result<platform::vm::PageAccess> protect_virtual(
        core::HostVirtAddr address,
        core::ByteSize size,
        platform::vm::PageAccess new_access) noexcept override;

    [[nodiscard]] OsMemoryCallCounts call_counts() const noexcept override;
    void reset_call_counts() noexcept override;

private:
    void record_call(OsMemoryOp op) noexcept;

    std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(OsMemoryOp::Count)> counts_{};
};

class FaultInjectingOsMemoryProvider final : public IOsMemoryProvider {
public:
    explicit FaultInjectingOsMemoryProvider(std::shared_ptr<IOsMemoryProvider> delegate = nullptr);

    void fail_on_nth_call(
        OsMemoryOp op,
        std::uint64_t nth_from_one,
        core::Error injected_error) noexcept;

    void clear_faults() noexcept;

    [[nodiscard]] core::Result<core::HostVirtAddr> reserve_placeholder_aperture(
        core::ByteSize size,
        std::uint64_t alignment = 0) noexcept override;

    [[nodiscard]] core::Result<core::HostVirtAddr> reserve_virtual(
        core::ByteSize size,
        std::uint64_t alignment = 0) noexcept override;

    [[nodiscard]] core::Status commit_virtual(
        core::HostVirtAddr address,
        core::ByteSize size,
        platform::vm::PageAccess access) noexcept override;

    [[nodiscard]] core::Status decommit_virtual(
        core::HostVirtAddr address,
        core::ByteSize size) noexcept override;

    [[nodiscard]] core::Status release_virtual(core::HostVirtAddr base) noexcept override;

    [[nodiscard]] core::Status split_placeholder(
        core::HostVirtAddr address,
        core::ByteSize size) noexcept override;

    [[nodiscard]] core::Status coalesce_placeholders(
        core::HostVirtAddr address,
        core::ByteSize size) noexcept override;

    [[nodiscard]] core::Result<void*> create_section(
        core::ByteSize size,
        platform::vm::PageAccess max_access) noexcept override;

    [[nodiscard]] core::Status close_section(void* section_handle) noexcept override;

    [[nodiscard]] core::Result<core::HostVirtAddr> map_section_view(
        void* section_handle,
        core::HostVirtAddr target_placeholder,
        core::ByteSize section_offset,
        core::ByteSize view_size,
        platform::vm::PageAccess access) noexcept override;

    [[nodiscard]] core::Status unmap_section_view_preserve_placeholder(
        core::HostVirtAddr view_base) noexcept override;

    [[nodiscard]] core::Result<platform::vm::PageAccess> protect_virtual(
        core::HostVirtAddr address,
        core::ByteSize size,
        platform::vm::PageAccess new_access) noexcept override;

    [[nodiscard]] OsMemoryCallCounts call_counts() const noexcept override;
    void reset_call_counts() noexcept override;

private:
    struct FaultRule {
        OsMemoryOp op{OsMemoryOp::ReservePlaceholderAperture};
        std::uint64_t nth_from_one{0};
        core::Error error{};
        bool triggered{false};
    };

    [[nodiscard]] core::Status check_fault(OsMemoryOp op) noexcept;

    std::shared_ptr<IOsMemoryProvider> delegate_{};
    mutable std::mutex fault_mutex_{};
    std::vector<FaultRule> rules_{};
    std::array<std::uint64_t, static_cast<std::size_t>(OsMemoryOp::Count)> fault_op_calls_{};
    std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(OsMemoryOp::Count)>
        total_counts_{};
};

}  // namespace pz::memory
