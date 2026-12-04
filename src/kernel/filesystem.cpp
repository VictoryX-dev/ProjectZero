// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>

#include <pz/kernel/filesystem.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <new>
#include <string>
#include <vector>

namespace pz::kernel {

namespace {

[[nodiscard]] core::Result<std::wstring> utf8_to_wide(std::string_view utf8) noexcept {
    if (utf8.empty()) {
        return std::wstring{};
    }
    const int needed = MultiByteToWideChar(
        CP_UTF8,
        MB_ERR_INVALID_CHARS,
        utf8.data(),
        static_cast<int>(utf8.size()),
        nullptr,
        0);
    if (needed <= 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid UTF-8 path string",
            static_cast<std::uint32_t>(GetLastError())));
    }
    try {
        std::wstring wide(static_cast<std::size_t>(needed), L'\0');
        const int written = MultiByteToWideChar(
            CP_UTF8,
            MB_ERR_INVALID_CHARS,
            utf8.data(),
            static_cast<int>(utf8.size()),
            wide.data(),
            needed);
        if (written <= 0) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "UTF-8 to UTF-16 path conversion failed",
                static_cast<std::uint32_t>(GetLastError())));
        }
        return wide;
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "out of memory converting UTF-8 path"));
    }
}

[[nodiscard]] core::Result<std::wstring> query_final_path_by_handle(HANDLE h) noexcept {
    const DWORD needed = GetFinalPathNameByHandleW(
        h, nullptr, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (needed == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "GetFinalPathNameByHandleW size query failed",
            static_cast<std::uint32_t>(GetLastError())));
    }
    try {
        std::wstring buf(static_cast<std::size_t>(needed), L'\0');
        const DWORD written = GetFinalPathNameByHandleW(
            h, buf.data(), needed, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (written == 0 || written >= needed) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "GetFinalPathNameByHandleW read failed",
                static_cast<std::uint32_t>(GetLastError())));
        }
        buf.resize(static_cast<std::size_t>(written));
        return buf;
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "out of memory reading canonical path"));
    }
}

[[nodiscard]] bool starts_with_ordinal_ci(
    const std::wstring& full_path,
    const std::wstring& prefix) noexcept {
    if (full_path.size() <= prefix.size()) {
        return false;
    }
    const int cmp = CompareStringOrdinal(
        full_path.c_str(),
        static_cast<int>(prefix.size()),
        prefix.c_str(),
        static_cast<int>(prefix.size()),
        TRUE);
    return cmp == CSTR_EQUAL;
}

[[nodiscard]] core::Status validate_and_split_relative_path(
    std::string_view rel_utf8,
    std::vector<std::wstring>& out_components) noexcept {
    if (rel_utf8.empty()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "relative file path must not be empty"));
    }

    // Reject NUL, leading slash/backslash, drive letters, UNC paths, and NTFS ADS ':'.
    if (rel_utf8.front() == '/' || rel_utf8.front() == '\\') {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PermissionDenied,
            "absolute or UNC paths are forbidden in SandboxedFileSystem"));
    }
    for (char ch : rel_utf8) {
        if (ch == '\0') {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "path contains embedded NUL character"));
        }
        if (ch == ':') {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PermissionDenied,
                "drive specifiers and NTFS alternate data streams (:) are forbidden"));
        }
    }

    std::size_t start = 0;
    while (start < rel_utf8.size()) {
        std::size_t sep = rel_utf8.find_first_of("/\\", start);
        if (sep == std::string_view::npos) {
            sep = rel_utf8.size();
        }
        const std::string_view seg = rel_utf8.substr(start, sep - start);
        start = (sep < rel_utf8.size()) ? (sep + 1) : sep;

        if (seg.empty()) {
            continue;
        }
        if (seg == "." || seg == "..") {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PermissionDenied,
                "path traversal segments ('.' or '..') are forbidden in SandboxedFileSystem"));
        }
        auto wseg = utf8_to_wide(seg);
        if (!wseg.has_value()) {
            return std::unexpected(wseg.error());
        }
        try {
            out_components.push_back(std::move(*wseg));
        } catch (...) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory,
                "out of memory splitting path components"));
        }
    }

    if (out_components.empty()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "relative path has no filename component"));
    }
    return {};
}

[[nodiscard]] std::uint64_t query_sector_alignment_for_root(const std::wstring& final_root) noexcept {
    // Strip leading "\\?\" prefix for GetDiskFreeSpaceW volume root lookup.
    std::wstring vol = final_root;
    if (vol.size() >= 4 && vol.compare(0, 4, L"\\\\?\\") == 0) {
        vol.erase(0, 4);
    }
    if (vol.size() >= 2 && vol[1] == L':') {
        std::wstring drive_root = vol.substr(0, 2) + L"\\";
        DWORD spc = 0;
        DWORD bps = 0;
        DWORD free_clusters = 0;
        DWORD total_clusters = 0;
        if (GetDiskFreeSpaceW(drive_root.c_str(), &spc, &bps, &free_clusters, &total_clusters) != 0 &&
            bps != 0) {
            return (std::max<std::uint64_t>)(static_cast<std::uint64_t>(bps), 4096ULL);
        }
    }
    return 4096ULL;
}

}  // namespace

SandboxedFile::SandboxedFile(
    void* native_handle,
    std::uint64_t file_size,
    bool unbuffered,
    std::uint64_t sector_alignment,
    std::filesystem::path canonical_path) noexcept
    : KernelObject(KernelObjectType::File),
      handle_(native_handle),
      file_size_(file_size),
      unbuffered_(unbuffered),
      sector_alignment_(sector_alignment),
      canonical_path_(std::move(canonical_path)) {}

SandboxedFile::~SandboxedFile() {
    if (handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE) {
        CloseHandle(static_cast<HANDLE>(handle_));
        handle_ = nullptr;
    }
}

SandboxedFileSystem::SandboxedFileSystem(
    std::filesystem::path canonical_root,
    std::wstring root_prefix_with_sep,
    std::uint64_t sector_alignment) noexcept
    : canonical_root_(std::move(canonical_root)),
      root_prefix_with_sep_(std::move(root_prefix_with_sep)),
      sector_alignment_(sector_alignment) {}

core::Result<std::unique_ptr<SandboxedFileSystem>> SandboxedFileSystem::create(
    const std::filesystem::path& root_directory) noexcept {
    if (root_directory.empty()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "SandboxedFileSystem root_directory must not be empty"));
    }

    HANDLE dir_handle = CreateFileW(
        root_directory.c_str(),
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS,
        nullptr);
    if (dir_handle == INVALID_HANDLE_VALUE) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "failed to open SandboxedFileSystem root directory",
            static_cast<std::uint32_t>(GetLastError())));
    }

    BY_HANDLE_FILE_INFORMATION info{};
    const BOOL info_ok = GetFileInformationByHandle(dir_handle, &info);
    const DWORD info_err = (info_ok != 0) ? ERROR_SUCCESS : GetLastError();
    if (info_ok == 0) {
        CloseHandle(dir_handle);
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "GetFileInformationByHandle failed on root directory",
            static_cast<std::uint32_t>(info_err)));
    }
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        CloseHandle(dir_handle);
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "SandboxedFileSystem root path is not a directory"));
    }

    auto final_root = query_final_path_by_handle(dir_handle);
    CloseHandle(dir_handle);
    if (!final_root.has_value()) {
        return std::unexpected(final_root.error());
    }

    try {
        std::wstring prefix = *final_root;
        while (!prefix.empty() && prefix.back() == L'\\') {
            prefix.pop_back();
        }
        std::filesystem::path canon_path{prefix};
        prefix.push_back(L'\\');
        const std::uint64_t sector_align = query_sector_alignment_for_root(*final_root);
        return std::unique_ptr<SandboxedFileSystem>(
            new SandboxedFileSystem(std::move(canon_path), std::move(prefix), sector_align));
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "failed to allocate SandboxedFileSystem"));
    }
}

core::Result<KernelObjectRef<SandboxedFile>> SandboxedFileSystem::open_file_read_only(
    std::string_view relative_utf8_path,
    const FileOpenOptions& options) const noexcept {
    std::vector<std::wstring> components;
    if (auto st = validate_and_split_relative_path(relative_utf8_path, components); !st.has_value()) {
        return std::unexpected(st.error());
    }

    std::wstring candidate = root_prefix_with_sep_;
    try {
        // Verify no intermediate directory component is a reparse point / symlink / junction.
        for (std::size_t i = 0; i < components.size(); ++i) {
            if (i > 0) {
                candidate.push_back(L'\\');
            }
            candidate.append(components[i]);

            if (i + 1 < components.size()) {
                const DWORD attrs = GetFileAttributesW(candidate.c_str());
                if (attrs == INVALID_FILE_ATTRIBUTES) {
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::PlatformWin32,
                        "intermediate directory missing or inaccessible",
                        static_cast<std::uint32_t>(GetLastError())));
                }
                if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::PermissionDenied,
                        "symlink/junction/reparse-point traversal is forbidden in SandboxedFileSystem"));
                }
            }
        }
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "out of memory constructing sandboxed path"));
    }

    DWORD flags = FILE_FLAG_OVERLAPPED | FILE_FLAG_OPEN_REPARSE_POINT;
    if (options.unbuffered) {
        flags |= FILE_FLAG_NO_BUFFERING;
    }

    HANDLE h = CreateFileW(
        candidate.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ,
        nullptr,
        OPEN_EXISTING,
        flags,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "CreateFileW failed in SandboxedFileSystem",
            static_cast<std::uint32_t>(GetLastError())));
    }

    // Post-open verification strictly on the opened Win32 HANDLE (prevents TOCTOU & reparse escapes).
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileInformationByHandle(h, &info) == 0) {
        const DWORD err = GetLastError();
        CloseHandle(h);
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "GetFileInformationByHandle failed on opened file",
            static_cast<std::uint32_t>(err)));
    }

    if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        CloseHandle(h);
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PermissionDenied,
            "SandboxedFileSystem refuses to open directories as files"));
    }

    if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        CloseHandle(h);
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PermissionDenied,
            "SandboxedFileSystem refuses symlink/junction/reparse-point targets"));
    }

    auto final_path = query_final_path_by_handle(h);
    if (!final_path.has_value()) {
        CloseHandle(h);
        return std::unexpected(final_path.error());
    }

    if (!starts_with_ordinal_ci(*final_path, root_prefix_with_sep_)) {
        CloseHandle(h);
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PermissionDenied,
            "resolved file path escapes SandboxedFileSystem canonical root"));
    }

    const std::uint64_t file_size =
        (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32u) |
        static_cast<std::uint64_t>(info.nFileSizeLow);

    try {
        auto* raw = new (std::nothrow) SandboxedFile(
            h,
            file_size,
            options.unbuffered,
            sector_alignment_,
            std::filesystem::path{*final_path});
        if (raw == nullptr) {
            CloseHandle(h);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory,
                "failed to allocate SandboxedFile"));
        }
        return KernelObjectRef<SandboxedFile>::adopt(raw);
    } catch (...) {
        CloseHandle(h);
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "failed to construct SandboxedFile"));
    }
}

}  // namespace pz::kernel
