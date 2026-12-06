// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-064: the persistent local storage area: how much room the title's own storage folder has. Adapted
// to C++ from ReVIctory (GPL-3.0-or-later, commit 22c60db, crates/victory-hle/src/modules/storage.rs:
// the object table, the space accounting and the prompt for space; apps/victory/src/run.rs: the folder
// layout).
//
// One object is served, under two identifier pairs (see console_services.cpp). What it works on is the
// embedder's data root (ConsoleRuntimeConfig::data_root -> TitleStorage::data_root): the title's folder
// is <data_root>/<title id as 8 hex digits>/storage, created on first use by the space query or the
// path queries (nothing is created by any other call, and nothing outside the data root). The quota is
// the size the title's own manifest asks for (TitleStorage::persistent_storage_bytes).
//
// Without a data root there is no storage: every method answers HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED)
// and nothing is created. A data root that lies inside the title's package (the folder the guest
// runtime serves read-only as the package drive) is refused the same way, recorded once: this runtime
// never writes inside the package.
//
// Implemented: space (0x28: used bytes by walking the folder, the quota, what is left of it, and what
// the host disk allows now) and the prompt for space (0x30 / 0x38: there is nobody to ask, so it is
// granted when the quota has the room and declined otherwise).
//
// The folder's path (0x18 size, 0x20 text) is the root of a drive: the path a title is given must open
// through the guest's own file layer, so the folder is mounted there as the guest's one writable drive
// (GuestProcessServices::mount_writable_drive; ReVIctory storage.rs `folder` / files.rs `mount`) and the
// answer is "<letter>:\" - normally "Z:\". The host path is never shown to the guest. A mount the file
// layer refuses (the process already has another directory mounted, or there is no guest process) is
// recorded once and the call fails with E_FAIL: no path is made up.

#include "console_service_internal.hpp"

#include <algorithm>
#include <cstdio>
#include <cwctype>
#include <filesystem>

#include "pz/abi/abi_provider.hpp"
#include "pz/kernel/filesystem.hpp"

namespace pz::abi::console_services::detail {

namespace {

wchar_t lower(wchar_t c) noexcept {
    return static_cast<wchar_t>(std::towlower(static_cast<wint_t>(c)));
}

}  // namespace

bool path_inside(const std::filesystem::path& child, const std::filesystem::path& root) {
    const std::wstring c = child.wstring();
    std::wstring r = root.wstring();
    while (r.size() > 1u && (r.back() == L'\\' || r.back() == L'/')) {
        r.pop_back();
    }
    if (r.empty() || c.size() < r.size()) {
        return false;
    }
    for (std::size_t i = 0; i < r.size(); ++i) {
        if (lower(c[i]) != lower(r[i])) {
            return false;
        }
    }
    return c.size() == r.size() || c[r.size()] == L'\\' || c[r.size()] == L'/' || r.back() == L'\\' || r.back() == L'/';
}

TitleFolder title_folder(ConsoleServices::Impl* im, std::string_view leaf, bool create, std::filesystem::path* out) {
    std::filesystem::path data_root;
    std::uint32_t title_id = 0;
    {
        std::lock_guard lk{im->mu};
        data_root = im->storage.data_root;
        title_id = im->title_id;
    }
    if (data_root.empty()) {
        return TitleFolder::None;
    }
    std::error_code ec;
    std::filesystem::path folder = std::filesystem::weakly_canonical(data_root, ec);
    if (ec) {
        return TitleFolder::Failed;
    }
    folder = folder / title_id_text(title_id) / std::filesystem::path{std::string{leaf}};
    if (im->process != nullptr) {
        // The package folder as the guest runtime serves it.
        if (const auto* fs = im->process->asset_filesystem(); fs != nullptr) {
            std::filesystem::path package = std::filesystem::weakly_canonical(fs->canonical_root(), ec);
            if (ec) {
                return TitleFolder::Failed;
            }
            if (path_inside(folder, package)) {
                return TitleFolder::InsidePackage;
            }
        }
    }
    if (create) {
        std::filesystem::create_directories(folder, ec);
        if (ec || !std::filesystem::is_directory(folder, ec)) {
            return TitleFolder::Failed;
        }
    }
    *out = std::move(folder);
    return TitleFolder::Ready;
}

namespace {

// XPersistentLocalStorageSpaceInfo.
struct SpaceInfo {
    std::uint64_t available_free;  // writable now
    std::uint64_t total_free;      // left in the quota
    std::uint64_t used;
    std::uint64_t total;  // the quota
};
static_assert(sizeof(SpaceInfo) == 32);

char g_prompt_identity = 0;

using Folder = TitleFolder;

// Where the title's storage folder is, and whether it may be used. `create` makes the folder.
Folder storage_folder(ConsoleServices::Impl* im, bool create, std::filesystem::path* out, std::uint64_t* quota) {
    {
        std::lock_guard lk{im->mu};
        *quota = im->storage.persistent_storage_bytes;
    }
    return title_folder(im, "storage", create, out);
}

// The HRESULT of a storage that is not there, with the refusal recorded when it is not simply absent.
HRESULT no_folder(ConsoleServices::Impl* im, Folder state) noexcept {
    switch (state) {
        case Folder::InsidePackage:
            try {
                gap(im, "persistent local storage: the data root lies inside the package; storage refused");
            } catch (...) {
            }
            return kENotSupported;
        case Folder::Failed:
            return kEFail;
        default:
            return kENotSupported;
    }
}

// Bytes in the regular files below `dir`; false if any part could not be read.
bool used_bytes(const std::filesystem::path& dir, std::uint64_t* used) {
    std::error_code ec;
    std::filesystem::recursive_directory_iterator it{dir, std::filesystem::directory_options::none, ec};
    if (ec) {
        return false;
    }
    std::uint64_t sum = 0;
    for (const std::filesystem::recursive_directory_iterator end; it != end; it.increment(ec)) {
        if (ec) {
            return false;
        }
        std::error_code entry_ec;
        if (it->is_regular_file(entry_ec)) {
            const std::uintmax_t size = it->file_size(entry_ec);
            if (entry_ec) {
                return false;
            }
            sum += size;
        } else if (entry_ec) {
            return false;
        }
    }
    if (ec) {
        return false;
    }
    *used = sum;
    return true;
}

// What the host disk under `dir` allows now; `unknown` if the disk does not say.
std::uint64_t disk_free(const std::filesystem::path& dir, std::uint64_t unknown) noexcept {
    ULARGE_INTEGER free_to_caller{};
    if (::GetDiskFreeSpaceExW(dir.c_str(), &free_to_caller, nullptr, nullptr) != 0) {
        return free_to_caller.QuadPart;
    }
    return unknown;
}

HRESULT space(ConsoleServices::Impl* im, SpaceInfo* info) {
    std::filesystem::path folder;
    std::uint64_t quota = 0;
    const Folder state = storage_folder(im, true, &folder, &quota);
    if (state != Folder::Ready) {
        return no_folder(im, state);
    }
    std::uint64_t used = 0;
    if (!used_bytes(folder, &used)) {
        return kEFail;
    }
    const std::uint64_t left = quota > used ? quota - used : 0u;
    info->available_free = std::min(left, disk_free(folder, left));
    info->total_free = left;
    info->used = used;
    info->total = quota;
    return S_OK;
}

HRESULT WINAPI storage_query_interface(void* self, const GUID* iid, void** out) noexcept {
    std::size_t n = 0;
    const GUID* const* known = storage_iids(&n);
    return query_interface_impl(self, iid, out, known, n);
}

// The storage folder as the guest opens it: the root of the writable drive mounted over it ("Z:\").
// S_OK and the text; else the HRESULT of a storage that is not there, or E_FAIL for a mount the guest's
// file layer refused (recorded).
HRESULT mounted_root(ConsoleServices::Impl* im, std::string* text) {
    std::filesystem::path folder;
    std::uint64_t quota = 0;
    const Folder state = storage_folder(im, true, &folder, &quota);
    if (state != Folder::Ready) {
        return no_folder(im, state);
    }
    if (im->process == nullptr) {
        gap(im, "persistent local storage path: no guest process to mount the folder in");
        return kEFail;
    }
    const auto letter = im->process->mount_writable_drive(folder);
    if (!letter.has_value()) {
        gap(im, "persistent local storage path: the folder could not be mounted as a drive: " +
                    std::string{letter.error().message});
        return kEFail;
    }
    *text = std::string{static_cast<char>(*letter), ':', '\\'};
    return S_OK;
}

// 0x18 XPersistentLocalStorageGetPathSize(out): the bytes the path needs, its terminator included.
HRESULT WINAPI storage_path_size(void* /*self*/, std::size_t* out) noexcept {
    ConsoleServices::Impl* const im = active();
    if (im == nullptr) {
        return kEUnexpected;
    }
    try {
        std::string text;
        const HRESULT hr = mounted_root(im, &text);
        if (hr < 0) {
            return hr;
        }
        if (out == nullptr) {
            return kEInvalidArg;
        }
        *out = text.size() + 1u;
        return S_OK;
    } catch (...) {
        return kEFail;
    }
}

// 0x20 XPersistentLocalStorageGetPath(size, buffer, used): the path, terminated. A size that does not
// hold it fails with E_FAIL (the console's documented result, as ReVIctory answers it); `used` is
// optional.
HRESULT WINAPI storage_path(void* /*self*/, std::size_t size, char* buffer, std::size_t* used) noexcept {
    ConsoleServices::Impl* const im = active();
    if (im == nullptr) {
        return kEUnexpected;
    }
    try {
        std::string text;
        const HRESULT hr = mounted_root(im, &text);
        if (hr < 0) {
            return hr;
        }
        if (size <= text.size()) {
            return kEFail;
        }
        if (buffer == nullptr) {
            return kENotSufficientBuffer;
        }
        std::copy(text.begin(), text.end(), buffer);
        buffer[text.size()] = '\0';
        if (used != nullptr) {
            *used = text.size() + 1u;
        }
        return S_OK;
    } catch (...) {
        return kEFail;
    }
}

// 0x28 XPersistentLocalStorageGetSpaceInfo(out)
HRESULT WINAPI storage_space_info(void* /*self*/, SpaceInfo* out) noexcept {
    ConsoleServices::Impl* const im = active();
    if (im == nullptr) {
        return kEUnexpected;
    }
    if (out == nullptr) {
        return kEInvalidArg;
    }
    try {
        SpaceInfo info{};
        const HRESULT hr = space(im, &info);
        if (hr >= 0) {
            *out = info;
        }
        return hr;
    } catch (...) {
        return kEFail;
    }
}

// 0x30 XPersistentLocalStoragePromptForSpaceAsync(bytes, block): nobody to ask; granted when the quota
// has the room, declined (E_ABORT) when it has not.
HRESULT WINAPI storage_prompt(void* /*self*/, std::uint64_t bytes, void* block) noexcept {
    ConsoleServices::Impl* const im = active();
    if (im == nullptr) {
        return kEUnexpected;
    }
    HRESULT hr = kEFail;
    try {
        SpaceInfo info{};
        hr = space(im, &info);
        if (hr >= 0) {
            hr = bytes <= info.total_free ? S_OK : kEAbort;
        }
    } catch (...) {
        hr = kEFail;
    }
    return async_finished(block, &g_prompt_identity, hr, nullptr, 0u);
}

// 0x38 XPersistentLocalStoragePromptForSpaceResult(block)
HRESULT WINAPI storage_prompt_result(void* /*self*/, void* block) noexcept {
    return async_get_result(block, &g_prompt_identity, 0u, nullptr, nullptr);
}

}  // namespace

const void* const* storage_table() noexcept {
    static const std::array<const void*, kTableSlots> table = [] {
        auto t = all_missing<kAreaStorage>();
        t[0] = slot(&storage_query_interface);
        t[1] = slot(&add_ref);
        t[2] = slot(&release);
        t[3] = slot(&storage_path_size);      // 0x18 (a recorded gap: see the file comment)
        t[4] = slot(&storage_path);           // 0x20 (the same)
        t[5] = slot(&storage_space_info);     // 0x28
        t[6] = slot(&storage_prompt);         // 0x30
        t[7] = slot(&storage_prompt_result);  // 0x38
        return t;
    }();
    return table.data();
}

}  // namespace pz::abi::console_services::detail
