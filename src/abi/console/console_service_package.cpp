// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-064: the package area: the title's own installation. Adapted to C++ from ReVIctory
// (GPL-3.0-or-later, commit 22c60db, crates/victory-hle/src/modules/xpackage.rs: the object table and
// the semantics of each method).
//
// What is true for a title run from a loose folder is what this area says: the package is the folder
// the guest runtime serves as the package drive (the title's own executable lives in it), it is
// installed completely and launchable, every chunk is ready, nothing is left to download, and no other
// package exists (no add-on, no content package, nothing to mount). The package identifier is the
// title id as eight upper-case hex digits (ReVIctory `identifier`; a title keeps it in 33 bytes). The
// installation size is the bytes of the files in the package folder, counted once on first use.
//
// Implemented: the current identifier (0x18), "is packaged" (0x20), installation monitors (create
// 0x28, close 0x30, progress 0x38, register 0x48 / unregister 0x50 for a callback that never runs
// because the installation never changes), chunk availability (0x60: ready), install order (0x70),
// installing chunks (0x80 / 0x88: already done, the result is a monitor), the download estimate
// (0x90: nothing), mount path and close (0xc8 / 0xd0: no mount handle exists), uninstalling a whole
// package (0x110: refused, only other packages could go), mounting a package (0x128 / 0x130: "no such
// package") and enumeration (0x138: content packages, none).
//
// Answers that are narrower than the truth, stated here: chunk availability reports "ready" for any
// selector, also for one the package has no chunk for (ReVIctory's shortcut; the console would report an
// invalid selector); the title asks only about its own chunks, which a full installation has.
//
// Not implemented, recorded as gaps when called: removing chunks (0x98: ReVIctory accepts the call and
// removes nothing, which would be a success that did nothing - the package folder is the user's), the
// enumeration of the game kind (0x138 with kind 0: the title's own package would have to be listed, and
// that needs the package details record handed to the callback), and every other table slot.
//
// Monitors all watch the same finished installation, so every monitor is the address of one object of
// this file; a handle that is not it is refused.

#include "console_service_internal.hpp"

#include <cstring>
#include <filesystem>

#include "pz/abi/abi_provider.hpp"
#include "pz/kernel/filesystem.hpp"

namespace pz::abi::console_services::detail {

namespace {

// "Could not resolve an identifier for the package" (xpackage.rs `NO_PACKAGE`).
constexpr HRESULT kNoPackage = static_cast<HRESULT>(0x89245208u);

// XPackageKind.
constexpr std::uint32_t kKindGame = 0u;
constexpr std::uint32_t kKindContent = 1u;

// XPackageInstallationProgress.
struct Progress {
    std::uint64_t total_bytes;
    std::uint64_t installed_bytes;
    std::uint64_t launch_bytes;
    bool launchable;
    bool completed;
};
static_assert(sizeof(Progress) == 32);

char g_monitor = 0;  // the one installation monitor: its address is the handle
char g_install_identity = 0;
char g_mount_identity = 0;

const void* monitor_handle() noexcept {
    return &g_monitor;
}

// True if `id` names this installation.
bool is_ours(const char* id) noexcept {
    ConsoleServices::Impl* const im = active();
    if (im == nullptr || id == nullptr) {
        return false;
    }
    try {
        std::uint32_t title_id = 0;
        {
            std::lock_guard lk{im->mu};
            title_id = im->title_id;
        }
        return title_id_text(title_id) == id;
    } catch (...) {
        return false;
    }
}

// Bytes in the package folder: the regular files below it, once. An entry that cannot be read counts
// nothing. 0 when there is no package folder to look at (no guest process).
std::uint64_t package_bytes() noexcept {
    ConsoleServices::Impl* const im = active();
    if (im == nullptr) {
        return 0u;
    }
    try {
        {
            std::lock_guard lk{im->mu};
            if (im->package_bytes.has_value()) {
                return *im->package_bytes;
            }
        }
        std::uint64_t sum = 0;
        if (im->process != nullptr) {
            if (const auto* fs = im->process->asset_filesystem(); fs != nullptr) {
                std::error_code ec;
                std::filesystem::recursive_directory_iterator it{fs->canonical_root(), std::filesystem::directory_options::skip_permission_denied, ec};
                for (const std::filesystem::recursive_directory_iterator end; !ec && it != end; it.increment(ec)) {
                    std::error_code entry_ec;
                    if (it->is_regular_file(entry_ec)) {
                        const std::uintmax_t size = it->file_size(entry_ec);
                        if (!entry_ec) {
                            sum += size;
                        }
                    }
                }
            }
        }
        std::lock_guard lk{im->mu};
        im->package_bytes = sum;
        return sum;
    } catch (...) {
        return 0u;
    }
}

HRESULT WINAPI package_query_interface(void* self, const GUID* iid, void** out) noexcept {
    std::size_t n = 0;
    const GUID* const* known = package_iids(&n);
    return query_interface_impl(self, iid, out, known, n);
}

// 0x18 XPackageGetCurrentProcessPackageIdentifier(size, buffer)
HRESULT WINAPI package_current_identifier(void* /*self*/, std::size_t size, char* buffer) noexcept {
    ConsoleServices::Impl* const im = active();
    if (im == nullptr) {
        return kEUnexpected;
    }
    try {
        std::uint32_t title_id = 0;
        {
            std::lock_guard lk{im->mu};
            title_id = im->title_id;
        }
        return put_string(title_id_text(title_id), size, buffer, nullptr);
    } catch (...) {
        return kEFail;
    }
}

// 0x20 XPackageIsPackagedProcess(): returns a bool, not an HRESULT.
bool WINAPI package_is_packaged(void* /*self*/) noexcept {
    return true;
}

// 0x28 XPackageCreateInstallationMonitor(id, selector count, selectors, interval ms, queue, out monitor)
HRESULT WINAPI package_create_monitor(void* /*self*/, const char* id, std::uint32_t /*selector_count*/, const void* /*selectors*/,
                                      std::uint32_t /*interval_ms*/, const void* /*queue*/, const void** out) noexcept {
    if (!is_ours(id)) {
        return kNoPackage;
    }
    if (out == nullptr) {
        return kEInvalidArg;
    }
    *out = monitor_handle();
    return S_OK;
}

// 0x30 XPackageCloseInstallationMonitor(monitor)
void WINAPI package_close_monitor(void* /*self*/, const void* /*monitor*/) noexcept {}

// 0x38 XPackageGetInstallationProgress(monitor, out): returns nothing, so a monitor that is not ours
// leaves `out` untouched.
void WINAPI package_progress(void* /*self*/, const void* monitor, Progress* out) noexcept {
    if (monitor != monitor_handle() || out == nullptr) {
        return;
    }
    const std::uint64_t bytes = package_bytes();
    *out = Progress{bytes, bytes, bytes, true, true};
}

// 0x48 XPackageRegisterInstallationProgressChanged(monitor, context, callback, out token): the
// installation is complete, so progress never changes and the callback never runs.
HRESULT WINAPI package_register_progress(void* /*self*/, const void* monitor, void* /*context*/, const void* /*callback*/,
                                         std::uint64_t* out) noexcept {
    ConsoleServices::Impl* const im = active();
    if (im == nullptr) {
        return kEUnexpected;
    }
    if (monitor != monitor_handle() || out == nullptr) {
        return kEInvalidArg;
    }
    *out = im->next_token.fetch_add(1u, std::memory_order_relaxed);
    return S_OK;
}

// 0x50 XPackageUnregisterInstallationProgressChanged(monitor, token, wait): true if `token` was handed
// out; nothing is pending to wait for.
bool WINAPI package_unregister_progress(void* /*self*/, const void* monitor, std::uint64_t token, bool /*wait*/) noexcept {
    ConsoleServices::Impl* const im = active();
    return im != nullptr && monitor == monitor_handle() && token != 0u && token < im->next_token.load(std::memory_order_relaxed);
}

// 0x60 XPackageFindChunkAvailability(id, selector count, selectors, out availability): 0, ready.
HRESULT WINAPI package_find_availability(void* /*self*/, const char* id, std::uint32_t /*selector_count*/, const void* /*selectors*/,
                                         std::uint32_t* out) noexcept {
    if (!is_ours(id)) {
        return kNoPackage;
    }
    if (out == nullptr) {
        return kEInvalidArg;
    }
    *out = 0u;
    return S_OK;
}

// 0x70 XPackageChangeChunkInstallOrder(id, selector count, selectors): every chunk is installed, so
// there is no order left to change.
HRESULT WINAPI package_change_order(void* /*self*/, const char* id, std::uint32_t /*selector_count*/, const void* /*selectors*/) noexcept {
    return is_ours(id) ? S_OK : kNoPackage;
}

// 0x80 XPackageInstallChunksAsync(id, selector count, selectors, interval ms, suppress confirmation,
// block): everything is installed, so the call is over at once and its result is a monitor.
HRESULT WINAPI package_install_chunks_async(void* /*self*/, const char* id, std::uint32_t /*selector_count*/, const void* /*selectors*/,
                                            std::uint32_t /*interval_ms*/, bool /*suppress_confirmation*/, void* block) noexcept {
    if (!is_ours(id)) {
        return async_finished(block, &g_install_identity, kNoPackage, nullptr, 0u);
    }
    const void* const monitor = monitor_handle();
    return async_finished(block, &g_install_identity, S_OK, &monitor, sizeof(monitor));
}

// 0x88 XPackageInstallChunksResult(block, out monitor)
HRESULT WINAPI package_install_chunks_result(void* /*self*/, void* block, const void** out) noexcept {
    if (out == nullptr) {
        return kEInvalidArg;
    }
    return async_get_result(block, &g_install_identity, sizeof(*out), out, nullptr);
}

// 0x90 XPackageEstimateDownloadSize(id, selector count, selectors, out bytes, out confirmation needed):
// nothing to download.
HRESULT WINAPI package_estimate_download(void* /*self*/, const char* id, std::uint32_t /*selector_count*/, const void* /*selectors*/,
                                         std::uint64_t* bytes, bool* confirm) noexcept {
    if (!is_ours(id)) {
        return kNoPackage;
    }
    if (bytes == nullptr) {
        return kEInvalidArg;
    }
    *bytes = 0u;
    if (confirm != nullptr) {
        *confirm = false;
    }
    return S_OK;
}

// 0xc8 XPackageGetMountPath(mount handle, size, buffer): a mount handle only comes from mounting another
// package, and none is mounted.
HRESULT WINAPI package_mount_path(void* /*self*/, const void* /*mount*/, std::size_t /*size*/, char* /*buffer*/) noexcept {
    return kEInvalidArg;
}

// 0xd0 XPackageCloseMountHandle(mount handle): no mount handle is ever issued; nothing to close.
void WINAPI package_close_mount(void* /*self*/, const void* /*mount*/) noexcept {}

// 0x110 XPackageUninstallPackage(id): only other packages are uninstalled this way, and none is
// installed; the title's own is not removed.
bool WINAPI package_uninstall_package(void* /*self*/, const char* /*id*/) noexcept {
    return false;
}

// 0x128 XPackageMountWithUiAsync(id, block): no other package is installed.
HRESULT WINAPI package_mount_async(void* /*self*/, const char* /*id*/, void* block) noexcept {
    return async_finished(block, &g_mount_identity, kNoPackage, nullptr, 0u);
}

// 0x130 XPackageMountWithUiResult(block, out mount handle)
HRESULT WINAPI package_mount_result(void* /*self*/, void* block, const void** out) noexcept {
    if (out == nullptr) {
        return kEInvalidArg;
    }
    return async_get_result(block, &g_mount_identity, sizeof(*out), out, nullptr);
}

// 0x138 XPackageEnumeratePackages(kind, scope, context, callback): content packages (kind 1) - there
// are none, so the callback never runs and the enumeration is complete. The game kind would list the
// title's own package: a recorded gap (see the file comment).
HRESULT WINAPI package_enumerate(void* /*self*/, std::uint32_t kind, std::uint32_t /*scope*/, void* /*context*/,
                                 const void* callback) noexcept {
    if (callback == nullptr || (kind != kKindGame && kind != kKindContent)) {
        return kEInvalidArg;
    }
    if (kind == kKindGame) {
        try {
            gap("package method at table offset 0x138 not implemented for the game kind: the title's own package "
                "would be listed");
        } catch (...) {
        }
        return kENotImpl;
    }
    return S_OK;
}

}  // namespace

const void* const* package_table() noexcept {
    static const std::array<const void*, kTableSlots> table = [] {
        auto t = all_missing<kAreaPackage>();
        t[0] = slot(&package_query_interface);
        t[1] = slot(&add_ref);
        t[2] = slot(&release);
        t[3] = slot(&package_current_identifier);       // 0x18
        t[4] = slot(&package_is_packaged);              // 0x20
        t[5] = slot(&package_create_monitor);           // 0x28
        t[6] = slot(&package_close_monitor);            // 0x30
        t[7] = slot(&package_progress);                 // 0x38
        t[9] = slot(&package_register_progress);        // 0x48
        t[10] = slot(&package_unregister_progress);     // 0x50
        t[12] = slot(&package_find_availability);       // 0x60
        t[14] = slot(&package_change_order);            // 0x70
        t[16] = slot(&package_install_chunks_async);    // 0x80
        t[17] = slot(&package_install_chunks_result);   // 0x88
        t[18] = slot(&package_estimate_download);       // 0x90
        // 0x98 (remove chunks) stays a recorded gap
        t[25] = slot(&package_mount_path);              // 0xc8
        t[26] = slot(&package_close_mount);             // 0xd0
        t[34] = slot(&package_uninstall_package);       // 0x110
        t[37] = slot(&package_mount_async);             // 0x128
        t[38] = slot(&package_mount_result);            // 0x130
        t[39] = slot(&package_enumerate);               // 0x138
        return t;
    }();
    return table.data();
}

}  // namespace pz::abi::console_services::detail
