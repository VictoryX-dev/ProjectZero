// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/services/save_container.hpp"

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <new>
#include <string>
#include <vector>

namespace pz::services {

namespace {

constexpr char kSaveMagic[4] = {'P', 'Z', 'S', 'V'};
constexpr std::uint32_t kSaveVersion = 1u;
constexpr std::wstring_view kBlobExtension = L".pzsv";

struct SaveBlobHeader {
    char magic[4]{};
    std::uint32_t version{kSaveVersion};
    std::uint64_t payload_bytes{0};
    std::uint64_t payload_fnv1a64{0};
};
static_assert(sizeof(SaveBlobHeader) == 24u);

[[nodiscard]] std::uint64_t fnv1a64(std::span<const std::byte> data) noexcept {
    std::uint64_t h = 14695981039346656037ULL;
    for (const std::byte b : data) {
        h ^= static_cast<std::uint64_t>(b);
        h *= 1099511628211ULL;
    }
    return h;
}

[[nodiscard]] bool is_safe_save_identifier(std::string_view name) noexcept {
    if (name.empty() || name.size() > 128u) {
        return false;
    }
    if (name == "." || name == "..") {
        return false;
    }
    if (name.back() == '.' || name.back() == ' ') {
        return false;
    }
    // Reject path traversal, UNC prefixes, drive letters, NTFS alternate data streams (':'),
    // and any character outside strict [A-Za-z0-9._-].
    for (const char ch : name) {
        const unsigned char u = static_cast<unsigned char>(ch);
        const bool ok =
            (u >= 'A' && u <= 'Z') ||
            (u >= 'a' && u <= 'z') ||
            (u >= '0' && u <= '9') ||
            u == '_' || u == '-' || u == '.';
        if (!ok) {
            return false;
        }
    }
    if (name.find("..") != std::string_view::npos) {
        return false;
    }
    return true;
}

[[nodiscard]] std::wstring ascii_to_wide(std::string_view s) {
    std::wstring out;
    out.reserve(s.size());
    for (const char c : s) {
        out.push_back(static_cast<wchar_t>(static_cast<unsigned char>(c)));
    }
    return out;
}

[[nodiscard]] std::wstring query_final_path_from_handle(HANDLE h) {
    if (h == INVALID_HANDLE_VALUE || h == nullptr) {
        return {};
    }
    DWORD needed = GetFinalPathNameByHandleW(h, nullptr, 0, FILE_NAME_NORMALIZED);
    if (needed == 0) {
        return {};
    }
    std::wstring buf(static_cast<std::size_t>(needed) + 1u, L'\0');
    const DWORD written = GetFinalPathNameByHandleW(
        h, buf.data(), static_cast<DWORD>(buf.size()), FILE_NAME_NORMALIZED);
    if (written == 0 || written >= buf.size()) {
        return {};
    }
    buf.resize(written);
    return buf;
}

[[nodiscard]] bool wide_starts_with_icase(std::wstring_view path, std::wstring_view prefix) noexcept {
    if (path.size() < prefix.size()) {
        return false;
    }
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        if (std::towlower(path[i]) != std::towlower(prefix[i])) {
            return false;
        }
    }
    if (path.size() == prefix.size()) {
        return true;
    }
    const wchar_t next = path[prefix.size()];
    return next == L'\\' || next == L'/';
}

[[nodiscard]] bool is_reparse_point_path(const std::filesystem::path& p) noexcept {
    const DWORD attrs = GetFileAttributesW(p.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        return false;
    }
    return (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u;
}

[[nodiscard]] bool handle_is_contained_and_regular(
    HANDLE h,
    std::wstring_view canonical_root_final,
    bool expect_directory) noexcept {
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileInformationByHandle(h, &info) == FALSE) {
        return false;
    }
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
        return false;
    }
    const bool is_dir = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u;
    if (is_dir != expect_directory) {
        return false;
    }
    try {
        const std::wstring final_p = query_final_path_from_handle(h);
        if (final_p.empty()) {
            return false;
        }
        return wide_starts_with_icase(final_p, canonical_root_final);
    } catch (...) {
        return false;
    }
}

[[nodiscard]] bool write_all_bytes(HANDLE h, const void* data, std::size_t len) noexcept {
    const auto* ptr = static_cast<const std::uint8_t*>(data);
    std::size_t remaining = len;
    while (remaining > 0u) {
        const DWORD chunk = static_cast<DWORD>((std::min<std::size_t>)(remaining, 0x4000'0000u));
        DWORD written = 0;
        if (WriteFile(h, ptr, chunk, &written, nullptr) == FALSE || written == 0) {
            return false;
        }
        ptr += written;
        remaining -= written;
    }
    return true;
}

}  // namespace

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

struct SaveContainerService::Impl {
    std::filesystem::path save_root{};
    std::wstring canonical_root_final{};
    SaveQuotaConfig quota{};

    // Level 5.60 leaf lock (ADR-040).
    mutable memory::ContentionMutex mutex{};
    std::atomic<std::uint64_t> writes_committed{0};
    std::atomic<std::uint64_t> reads_succeeded{0};
    std::atomic<std::uint64_t> deletes_succeeded{0};
    std::atomic<std::uint64_t> corruptions_detected{0};
    std::atomic<std::uint64_t> quota_rejections{0};
    std::atomic<std::uint64_t> path_rejections{0};

    [[nodiscard]] core::Result<std::filesystem::path> resolve_container_dir(
        std::string_view container_name,
        bool create_if_missing) noexcept {
        if (!is_safe_save_identifier(container_name)) {
            path_rejections.fetch_add(1ULL, std::memory_order_relaxed);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PermissionDenied,
                "invalid save container name (path traversal/ADS/reserved chars rejected)"));
        }
        try {
            const std::filesystem::path dir = save_root / ascii_to_wide(container_name);
            if (is_reparse_point_path(dir)) {
                path_rejections.fetch_add(1ULL, std::memory_order_relaxed);
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::PermissionDenied,
                    "save container path is a symlink or reparse point"));
            }
            if (create_if_missing) {
                std::error_code ec;
                (void)std::filesystem::create_directories(dir, ec);
            }
            HANDLE hdir = CreateFileW(
                dir.c_str(),
                FILE_LIST_DIRECTORY,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                nullptr);
            if (hdir == INVALID_HANDLE_VALUE) {
                const DWORD err = GetLastError();
                if (!create_if_missing && (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)) {
                    return dir;
                }
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::PlatformWin32,
                    "failed to open save container directory",
                    static_cast<std::uint32_t>(err)));
            }
            const bool ok = handle_is_contained_and_regular(hdir, canonical_root_final, true);
            CloseHandle(hdir);
            if (!ok) {
                path_rejections.fetch_add(1ULL, std::memory_order_relaxed);
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::PermissionDenied,
                    "save container escaped canonical save_root"));
            }
            return dir;
        } catch (const std::bad_alloc&) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory, "OOM resolving save container directory"));
        } catch (...) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "failed to resolve save container path"));
        }
    }

    struct ContainerScan {
        std::uint64_t total_payload_bytes{0};
        std::uint32_t blob_count{0};
        bool target_exists{false};
        std::uint64_t target_payload_bytes{0};
        std::vector<std::string> blob_names{};
    };

    [[nodiscard]] core::Result<ContainerScan> scan_container_unlocked(
        const std::filesystem::path& container_dir,
        std::wstring_view target_filename = {}) const noexcept {
        ContainerScan scan{};
        std::error_code ec;
        if (!std::filesystem::exists(container_dir, ec)) {
            return scan;
        }
        try {
            for (const auto& entry : std::filesystem::directory_iterator(container_dir, ec)) {
                if (ec) {
                    break;
                }
                if (is_reparse_point_path(entry.path())) {
                    continue;
                }
                const std::wstring fname = entry.path().filename().wstring();
                if (fname.size() <= kBlobExtension.size()) {
                    continue;
                }
                const std::wstring_view ext{
                    fname.data() + (fname.size() - kBlobExtension.size()), kBlobExtension.size()};
                if (ext != kBlobExtension) {
                    continue;
                }
                std::error_code sec;
                const std::uint64_t fsz = entry.file_size(sec);
                const std::uint64_t payload_sz =
                    (!sec && fsz >= sizeof(SaveBlobHeader)) ? (fsz - sizeof(SaveBlobHeader)) : 0ULL;
                ++scan.blob_count;
                scan.total_payload_bytes += payload_sz;
                if (!target_filename.empty() && fname == target_filename) {
                    scan.target_exists = true;
                    scan.target_payload_bytes = payload_sz;
                }
                const std::wstring stem = fname.substr(0u, fname.size() - kBlobExtension.size());
                std::string ascii_stem;
                ascii_stem.reserve(stem.size());
                for (const wchar_t wc : stem) {
                    ascii_stem.push_back(static_cast<char>(wc & 0x7Fu));
                }
                scan.blob_names.push_back(std::move(ascii_stem));
            }
            std::sort(scan.blob_names.begin(), scan.blob_names.end());
            return scan;
        } catch (const std::bad_alloc&) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory, "OOM scanning save container"));
        } catch (...) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32, "failed to enumerate save container"));
        }
    }
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

void SaveContainerService::ImplDeleter::operator()(Impl* p) const noexcept {
    delete p;
}

SaveContainerService::SaveContainerService(std::unique_ptr<Impl, ImplDeleter> impl) noexcept
    : impl_(std::move(impl)) {}

SaveContainerService::~SaveContainerService() noexcept = default;

core::Result<std::unique_ptr<SaveContainerService>> SaveContainerService::create(
    const std::filesystem::path& save_root,
    const SaveQuotaConfig& quota) noexcept {
    if (save_root.empty()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "save_root must be non-empty"));
    }
    if (quota.max_container_bytes == 0u || quota.max_blobs_per_container == 0u ||
        quota.max_blob_bytes == 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "SaveQuotaConfig limits must be non-zero"));
    }

    try {
        // Reject UNC roots or ADS syntax in root path.
        const std::wstring raw_w = save_root.wstring();
        if (raw_w.starts_with(L"\\\\") || raw_w.starts_with(L"//")) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PermissionDenied, "UNC save_root is forbidden"));
        }

        std::error_code ec;
        (void)std::filesystem::create_directories(save_root, ec);
        if (is_reparse_point_path(save_root)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PermissionDenied, "save_root cannot be a symlink/reparse point"));
        }

        HANDLE hroot = CreateFileW(
            save_root.c_str(),
            FILE_LIST_DIRECTORY,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
            nullptr);
        if (hroot == INVALID_HANDLE_VALUE) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "failed to open save_root directory",
                static_cast<std::uint32_t>(GetLastError())));
        }

        BY_HANDLE_FILE_INFORMATION info{};
        const BOOL got_info = GetFileInformationByHandle(hroot, &info);
        const std::wstring final_root = query_final_path_from_handle(hroot);
        CloseHandle(hroot);

        if (got_info == FALSE ||
            (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0u ||
            (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0u ||
            final_root.empty()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PermissionDenied,
                "save_root must be a canonical non-reparse directory"));
        }

        std::unique_ptr<Impl, ImplDeleter> impl(new (std::nothrow) Impl{});
        if (!impl) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory, "OOM allocating SaveContainerService::Impl"));
        }
        impl->save_root = std::filesystem::weakly_canonical(save_root, ec);
        if (ec || impl->save_root.empty()) {
            impl->save_root = save_root;
        }
        impl->canonical_root_final = final_root;
        impl->quota = quota;

        return std::unique_ptr<SaveContainerService>(new SaveContainerService(std::move(impl)));
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "OOM initializing SaveContainerService"));
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32, "unexpected error initializing SaveContainerService"));
    }
}

core::Status SaveContainerService::write_blob(
    std::string_view container_name,
    std::string_view blob_key,
    std::span<const std::byte> data) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "SaveContainerService not initialized"));
    }
    if (!is_safe_save_identifier(blob_key)) {
        impl_->path_rejections.fetch_add(1ULL, std::memory_order_relaxed);
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PermissionDenied,
            "invalid save blob key (path traversal/ADS/reserved chars rejected)"));
    }
    if (data.size() > impl_->quota.max_blob_bytes) {
        impl_->quota_rejections.fetch_add(1ULL, std::memory_order_relaxed);
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "save blob exceeds max_blob_bytes quota"));
    }

    std::unique_lock lock{impl_->mutex};
    const auto dir_res = impl_->resolve_container_dir(container_name, true);
    if (!dir_res.has_value()) {
        return std::unexpected(dir_res.error());
    }

    try {
        const std::wstring wkey = ascii_to_wide(blob_key);
        const std::wstring final_fname = wkey + std::wstring(kBlobExtension);
        const std::filesystem::path final_path = dir_res.value() / final_fname;
        const std::filesystem::path tmp_path = dir_res.value() / (final_fname + L".tmp");

        if (is_reparse_point_path(final_path) || is_reparse_point_path(tmp_path)) {
            impl_->path_rejections.fetch_add(1ULL, std::memory_order_relaxed);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PermissionDenied, "save blob path is a symlink/reparse point"));
        }

        const auto scan_res = impl_->scan_container_unlocked(dir_res.value(), final_fname);
        if (!scan_res.has_value()) {
            return std::unexpected(scan_res.error());
        }
        const auto& scan = scan_res.value();
        if (!scan.target_exists && scan.blob_count >= impl_->quota.max_blobs_per_container) {
            impl_->quota_rejections.fetch_add(1ULL, std::memory_order_relaxed);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory,
                "save container max_blobs_per_container quota exceeded"));
        }
        const std::uint64_t other_bytes =
            (scan.total_payload_bytes >= scan.target_payload_bytes)
                ? (scan.total_payload_bytes - scan.target_payload_bytes)
                : 0ULL;
        if (other_bytes + data.size() > impl_->quota.max_container_bytes) {
            impl_->quota_rejections.fetch_add(1ULL, std::memory_order_relaxed);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory,
                "save container max_container_bytes quota exceeded"));
        }

        SaveBlobHeader hdr{};
        std::memcpy(hdr.magic, kSaveMagic, sizeof(kSaveMagic));
        hdr.version = kSaveVersion;
        hdr.payload_bytes = static_cast<std::uint64_t>(data.size());
        hdr.payload_fnv1a64 = fnv1a64(data);

        HANDLE htmp = CreateFileW(
            tmp_path.c_str(),
            GENERIC_WRITE,
            0,
            nullptr,
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
            nullptr);
        if (htmp == INVALID_HANDLE_VALUE) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "failed to create temporary save blob file",
                static_cast<std::uint32_t>(GetLastError())));
        }

        if (!handle_is_contained_and_regular(htmp, impl_->canonical_root_final, false)) {
            CloseHandle(htmp);
            DeleteFileW(tmp_path.c_str());
            impl_->path_rejections.fetch_add(1ULL, std::memory_order_relaxed);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PermissionDenied,
                "temporary save blob escaped canonical save_root"));
        }

        const bool wrote_hdr = write_all_bytes(htmp, &hdr, sizeof(hdr));
        const bool wrote_body = wrote_hdr && (data.empty() || write_all_bytes(htmp, data.data(), data.size()));
        const BOOL flushed = wrote_body ? FlushFileBuffers(htmp) : FALSE;
        const DWORD io_err = (wrote_body && flushed != FALSE) ? 0u : GetLastError();
        CloseHandle(htmp);

        if (!wrote_body || flushed == FALSE) {
            DeleteFileW(tmp_path.c_str());
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "failed to write and flush temporary save blob",
                static_cast<std::uint32_t>(io_err)));
        }

        if (MoveFileExW(
                tmp_path.c_str(),
                final_path.c_str(),
                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == FALSE) {
            const DWORD mv_err = GetLastError();
            DeleteFileW(tmp_path.c_str());
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "MoveFileExW atomic save commit failed",
                static_cast<std::uint32_t>(mv_err)));
        }

        impl_->writes_committed.fetch_add(1ULL, std::memory_order_relaxed);
        return core::Status{};
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "OOM writing save blob"));
    }
}

core::Result<std::vector<std::byte>> SaveContainerService::read_blob(
    std::string_view container_name,
    std::string_view blob_key) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "SaveContainerService not initialized"));
    }
    if (!is_safe_save_identifier(blob_key)) {
        impl_->path_rejections.fetch_add(1ULL, std::memory_order_relaxed);
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PermissionDenied, "invalid save blob key"));
    }

    std::unique_lock lock{impl_->mutex};
    const auto dir_res = impl_->resolve_container_dir(container_name, false);
    if (!dir_res.has_value()) {
        return std::unexpected(dir_res.error());
    }

    try {
        const std::filesystem::path final_path =
            dir_res.value() / (ascii_to_wide(blob_key) + std::wstring(kBlobExtension));
        if (is_reparse_point_path(final_path)) {
            impl_->path_rejections.fetch_add(1ULL, std::memory_order_relaxed);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PermissionDenied, "save blob path is a symlink/reparse point"));
        }

        HANDLE hf = CreateFileW(
            final_path.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
            nullptr);
        if (hf == INVALID_HANDLE_VALUE) {
            const DWORD err = GetLastError();
            return std::unexpected(core::Error::make(
                (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)
                    ? core::ErrorCategory::InvalidArgument
                    : core::ErrorCategory::PlatformWin32,
                "save blob not found or unreadable",
                static_cast<std::uint32_t>(err)));
        }

        if (!handle_is_contained_and_regular(hf, impl_->canonical_root_final, false)) {
            CloseHandle(hf);
            impl_->path_rejections.fetch_add(1ULL, std::memory_order_relaxed);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PermissionDenied,
                "save blob escaped canonical save_root"));
        }

        LARGE_INTEGER fsz{};
        if (GetFileSizeEx(hf, &fsz) == FALSE || fsz.QuadPart < 0) {
            const DWORD err = GetLastError();
            CloseHandle(hf);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "GetFileSizeEx failed for save blob",
                static_cast<std::uint32_t>(err)));
        }

        const auto total_bytes = static_cast<std::uint64_t>(fsz.QuadPart);
        if (total_bytes < sizeof(SaveBlobHeader) ||
            total_bytes > sizeof(SaveBlobHeader) + impl_->quota.max_blob_bytes) {
            CloseHandle(hf);
            impl_->corruptions_detected.fetch_add(1ULL, std::memory_order_relaxed);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "CorruptedSaveBlob: truncated or oversized save blob envelope"));
        }

        std::vector<std::byte> raw(static_cast<std::size_t>(total_bytes));
        std::size_t off = 0u;
        while (off < raw.size()) {
            const DWORD chunk = static_cast<DWORD>((std::min<std::size_t>)(raw.size() - off, 0x4000'0000u));
            DWORD got = 0;
            if (ReadFile(hf, raw.data() + off, chunk, &got, nullptr) == FALSE || got == 0) {
                const DWORD err = GetLastError();
                CloseHandle(hf);
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::PlatformWin32,
                    "ReadFile failed for save blob",
                    static_cast<std::uint32_t>(err)));
            }
            off += got;
        }
        CloseHandle(hf);

        SaveBlobHeader hdr{};
        std::memcpy(&hdr, raw.data(), sizeof(hdr));
        if (std::memcmp(hdr.magic, kSaveMagic, sizeof(kSaveMagic)) != 0 ||
            hdr.version != kSaveVersion ||
            sizeof(SaveBlobHeader) + hdr.payload_bytes != raw.size()) {
            impl_->corruptions_detected.fetch_add(1ULL, std::memory_order_relaxed);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "CorruptedSaveBlob: invalid PZSV header magic, version, or payload length"));
        }

        const std::span<const std::byte> payload{raw.data() + sizeof(SaveBlobHeader),
                                                 static_cast<std::size_t>(hdr.payload_bytes)};
        if (fnv1a64(payload) != hdr.payload_fnv1a64) {
            impl_->corruptions_detected.fetch_add(1ULL, std::memory_order_relaxed);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "CorruptedSaveBlob: FNV-1a64 integrity checksum mismatch"));
        }

        std::vector<std::byte> out(payload.begin(), payload.end());
        impl_->reads_succeeded.fetch_add(1ULL, std::memory_order_relaxed);
        return out;
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "OOM reading save blob"));
    }
}

core::Status SaveContainerService::delete_blob(
    std::string_view container_name,
    std::string_view blob_key) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "SaveContainerService not initialized"));
    }
    if (!is_safe_save_identifier(blob_key)) {
        impl_->path_rejections.fetch_add(1ULL, std::memory_order_relaxed);
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PermissionDenied, "invalid save blob key"));
    }

    std::unique_lock lock{impl_->mutex};
    const auto dir_res = impl_->resolve_container_dir(container_name, false);
    if (!dir_res.has_value()) {
        return std::unexpected(dir_res.error());
    }

    try {
        const std::filesystem::path final_path =
            dir_res.value() / (ascii_to_wide(blob_key) + std::wstring(kBlobExtension));
        if (is_reparse_point_path(final_path)) {
            impl_->path_rejections.fetch_add(1ULL, std::memory_order_relaxed);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PermissionDenied, "save blob path is a symlink/reparse point"));
        }
        if (DeleteFileW(final_path.c_str()) == FALSE) {
            const DWORD err = GetLastError();
            return std::unexpected(core::Error::make(
                (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)
                    ? core::ErrorCategory::InvalidArgument
                    : core::ErrorCategory::PlatformWin32,
                "failed to delete save blob",
                static_cast<std::uint32_t>(err)));
        }
        impl_->deletes_succeeded.fetch_add(1ULL, std::memory_order_relaxed);
        return core::Status{};
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "OOM deleting save blob"));
    }
}

core::Result<std::vector<std::string>> SaveContainerService::list_blobs(
    std::string_view container_name) const noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "SaveContainerService not initialized"));
    }
    std::unique_lock lock{impl_->mutex};
    const auto dir_res = impl_->resolve_container_dir(container_name, false);
    if (!dir_res.has_value()) {
        return std::unexpected(dir_res.error());
    }
    const auto scan = impl_->scan_container_unlocked(dir_res.value());
    if (!scan.has_value()) {
        return std::unexpected(scan.error());
    }
    return scan->blob_names;
}

core::Result<std::uint64_t> SaveContainerService::container_bytes_used(
    std::string_view container_name) const noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "SaveContainerService not initialized"));
    }
    std::unique_lock lock{impl_->mutex};
    const auto dir_res = impl_->resolve_container_dir(container_name, false);
    if (!dir_res.has_value()) {
        return std::unexpected(dir_res.error());
    }
    const auto scan = impl_->scan_container_unlocked(dir_res.value());
    if (!scan.has_value()) {
        return std::unexpected(scan.error());
    }
    return scan->total_payload_bytes;
}

const std::filesystem::path& SaveContainerService::canonical_save_root() const noexcept {
    static const std::filesystem::path kEmpty{};
    return impl_ ? impl_->save_root : kEmpty;
}

const SaveQuotaConfig& SaveContainerService::quota_config() const noexcept {
    static const SaveQuotaConfig kDefault{};
    return impl_ ? impl_->quota : kDefault;
}

SaveContainerMetrics SaveContainerService::metrics() const noexcept {
    SaveContainerMetrics m{};
    if (!impl_) {
        return m;
    }
    m.writes_committed = impl_->writes_committed.load(std::memory_order_relaxed);
    m.reads_succeeded = impl_->reads_succeeded.load(std::memory_order_relaxed);
    m.deletes_succeeded = impl_->deletes_succeeded.load(std::memory_order_relaxed);
    m.corruptions_detected = impl_->corruptions_detected.load(std::memory_order_relaxed);
    m.quota_rejections = impl_->quota_rejections.load(std::memory_order_relaxed);
    m.path_rejections = impl_->path_rejections.load(std::memory_order_relaxed);
    m.contention = impl_->mutex.snapshot();
    return m;
}

}  // namespace pz::services
