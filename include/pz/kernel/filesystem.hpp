// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <pz/core/error.hpp>
#include <pz/kernel/kernel_object.hpp>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string_view>

namespace pz::kernel {

struct FileOpenOptions {
    bool unbuffered{false};  // FILE_FLAG_NO_BUFFERING for storage benchmark isolation
};

class SandboxedFile final : public KernelObject {
public:
    SandboxedFile(
        void* native_handle,
        std::uint64_t file_size,
        bool unbuffered,
        std::uint64_t sector_alignment,
        std::filesystem::path canonical_path) noexcept;
    ~SandboxedFile() override;

    SandboxedFile(const SandboxedFile&) = delete;
    SandboxedFile& operator=(const SandboxedFile&) = delete;

    [[nodiscard]] std::uint64_t file_size() const noexcept { return file_size_; }
    [[nodiscard]] bool is_unbuffered() const noexcept { return unbuffered_; }
    [[nodiscard]] std::uint64_t sector_alignment() const noexcept { return sector_alignment_; }
    [[nodiscard]] void* native_handle() const noexcept { return handle_; }
    [[nodiscard]] const std::filesystem::path& canonical_path() const noexcept { return canonical_path_; }

    // Internal to pz_kernel IOCP backend: tracks single-time IOCP association per handle.
    [[nodiscard]] void* associated_iocp() const noexcept {
        return associated_iocp_.load(std::memory_order_acquire);
    }
    bool try_mark_associated_iocp(void* expected, void* iocp) const noexcept {
        return associated_iocp_.compare_exchange_strong(
            expected, iocp, std::memory_order_acq_rel, std::memory_order_acquire);
    }

private:
    void* handle_{nullptr};
    std::uint64_t file_size_{0};
    bool unbuffered_{false};
    std::uint64_t sector_alignment_{4096};
    std::filesystem::path canonical_path_{};
    mutable std::atomic<void*> associated_iocp_{nullptr};
};

class SandboxedFileSystem {
public:
    [[nodiscard]] static core::Result<std::unique_ptr<SandboxedFileSystem>> create(
        const std::filesystem::path& root_directory) noexcept;

    ~SandboxedFileSystem() noexcept = default;
    SandboxedFileSystem(const SandboxedFileSystem&) = delete;
    SandboxedFileSystem& operator=(const SandboxedFileSystem&) = delete;

    [[nodiscard]] core::Result<KernelObjectRef<SandboxedFile>> open_file_read_only(
        std::string_view relative_utf8_path,
        const FileOpenOptions& options = {}) const noexcept;

    [[nodiscard]] const std::filesystem::path& canonical_root() const noexcept { return canonical_root_; }
    [[nodiscard]] std::uint64_t volume_sector_alignment() const noexcept { return sector_alignment_; }

private:
    SandboxedFileSystem(
        std::filesystem::path canonical_root,
        std::wstring root_prefix_with_sep,
        std::uint64_t sector_alignment) noexcept;

    std::filesystem::path canonical_root_{};
    std::wstring root_prefix_with_sep_{};
    std::uint64_t sector_alignment_{4096};
};

}  // namespace pz::kernel
