// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/memory/os_memory_interface.hpp"

namespace pz::services {

struct SaveQuotaConfig {
    std::uint64_t max_container_bytes{64ULL * 1024ULL * 1024ULL};
    std::uint32_t max_blobs_per_container{128u};
    std::uint64_t max_blob_bytes{16ULL * 1024ULL * 1024ULL};
};

struct SaveContainerMetrics {
    std::uint64_t writes_committed{0};
    std::uint64_t reads_succeeded{0};
    std::uint64_t deletes_succeeded{0};
    std::uint64_t corruptions_detected{0};
    std::uint64_t quota_rejections{0};
    std::uint64_t path_rejections{0};
    memory::LockContentionSnapshot contention{};
};

// Sandboxed, quota-enforced, crash-safe transactional save storage (ADR-040, Lock Level 5.60 leaf).
// Strictly isolated from read-only SandboxedFileSystem assets; rejects "..", symlinks/reparse points,
// UNC paths, and NTFS alternate data streams (':'). Atomic commits via <blob>.tmp + "PZSV" FNV-1a64
// CRC header + FlushFileBuffers + MoveFileExW(MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH).
class SaveContainerService {
public:
    [[nodiscard]] static core::Result<std::unique_ptr<SaveContainerService>> create(
        const std::filesystem::path& save_root,
        const SaveQuotaConfig& quota = {}) noexcept;

    ~SaveContainerService() noexcept;

    SaveContainerService(const SaveContainerService&) = delete;
    SaveContainerService& operator=(const SaveContainerService&) = delete;

    [[nodiscard]] core::Status write_blob(
        std::string_view container_name,
        std::string_view blob_key,
        std::span<const std::byte> data) noexcept;

    [[nodiscard]] core::Result<std::vector<std::byte>> read_blob(
        std::string_view container_name,
        std::string_view blob_key) noexcept;

    [[nodiscard]] core::Status delete_blob(
        std::string_view container_name,
        std::string_view blob_key) noexcept;

    [[nodiscard]] core::Result<std::vector<std::string>> list_blobs(
        std::string_view container_name) const noexcept;

    [[nodiscard]] core::Result<std::uint64_t> container_bytes_used(
        std::string_view container_name) const noexcept;

    [[nodiscard]] const std::filesystem::path& canonical_save_root() const noexcept;
    [[nodiscard]] const SaveQuotaConfig& quota_config() const noexcept;
    [[nodiscard]] SaveContainerMetrics metrics() const noexcept;

private:
    struct Impl;
    struct ImplDeleter {
        void operator()(Impl* p) const noexcept;
    };

    explicit SaveContainerService(std::unique_ptr<Impl, ImplDeleter> impl) noexcept;

    std::unique_ptr<Impl, ImplDeleter> impl_{nullptr};
};

}  // namespace pz::services
