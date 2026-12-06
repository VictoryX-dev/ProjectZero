// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// ADR-064: the game-runtime service areas a console title gets from xgameruntime.dll.
//
// A title's linked runtime stub asks `QueryApiImpl(provider, interface, out)` for one object per
// area (task queues, system, user, ...) and then calls that object through its function table
// (ReVIctory, https://github.com/ReTerryDavis/ReVIctory, GPL-3.0-or-later, commit 22c60db:
// crates/victory-hle/src/modules/xgameruntime.rs and the area files next to it).
//
// ConsoleServices owns every area object of one guest process. The console runtime provider creates
// it in attach(), asks it first for every QueryApiImpl, and destroys it in on_guest_process_exit();
// a pair it does not implement is answered "not supported" by the provider and recorded there.
// An area method that is not implemented fails with an explicit status and is recorded once
// (gaps()); nothing answers success for work it did not do.
//
// Implemented areas (console_service_*.cpp): the task-queue area (task queues and async blocks; manual,
// immediate, thread-pool and serialized dispatch, the last two on provider threads - see
// console_service_tasks.cpp), the system area
// and the analytics area (fixed identity values of an offline retail console), the user area (one
// fixed, neutral, offline local user: console_service_user.cpp) and the game area (title id, feature
// checks, invites, game events: console_service_game.cpp), persistent local storage (space queries over
// a folder under the embedder's data root: console_service_storage.cpp) and the package area (the
// title's own installation, complete, no other package: console_service_package.cpp) and game saves
// (containers of named blobs kept on the host under the data root, replaced all or nothing:
// console_service_gamesave.cpp), networking (an offline console: no connectivity, registrations that never
// fire, anything needing the Xbox network service refused: console_service_network.cpp) and the display
// (SDR only; screen timeout deferrals that really keep the Windows display on while held:
// console_service_display.cpp). Nothing is derived from the host's user, machine or any personal data.
//
// One ConsoleServices may be active in a host process at a time (area methods are context-free
// function pointers).

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

struct _GUID;

namespace pz::exec {
class HostImportRegistry;
}

namespace pz::abi {
class GameUiHost;
class GuestProcessServices;
}

namespace pz::abi::console_services {

// The console the title is told it runs on (ReVIctory: crates/victory-gpu/src/console.rs `Console`).
// Series X unless set before the guest runs.
enum class ConsoleProfile : std::uint8_t { SeriesX = 0, SeriesS = 1 };

struct TitleStorage {
    std::filesystem::path data_root{};  // empty: no persistent storage
    std::string store_id{};
    std::uint64_t persistent_storage_bytes{0};
};

struct ServiceStats {
    std::uint64_t areas_served{0};      // QueryApiImpl calls answered with an area object
    std::uint64_t method_gap_calls{0};  // calls to an area method that is not implemented
};

class ConsoleServices {
public:
    // `process` (may be null: the thread-pool and serialized dispatch modes and the default process
    // queue then fail with E_NOTIMPL and a recorded gap) creates the provider threads those modes run
    // guest callbacks on; it must outlive this object.
    explicit ConsoleServices(exec::HostImportRegistry* registry, GuestProcessServices* process = nullptr);
    ~ConsoleServices();
    ConsoleServices(const ConsoleServices&) = delete;
    ConsoleServices& operator=(const ConsoleServices&) = delete;

    // Makes this the instance the area methods act on. False if another one is active.
    [[nodiscard]] bool activate() noexcept;

    // The host that shows the game UI's message and error dialogs (pz/abi/game_ui_host.hpp). Process-wide,
    // like the active instance; null (the default) removes it. Set it before the guest runs and clear it
    // after; the host must outlive every dialog it was given (they are withdrawn when the guest process
    // ends). Without one those slots fail with E_NOTIMPL and are recorded gaps.
    static void set_game_ui_host(GameUiHost* host) noexcept;

    // The console profile the system and analytics areas report; call before the guest runs.
    void set_console_profile(ConsoleProfile profile) noexcept;
    // The title id the game area reports (default: a fixed neutral value of this runtime that belongs
    // to no title); call before the guest runs.
    void set_title_id(std::uint32_t title_id) noexcept;
    // Where the title's persistent data lives and what its manifest asks for (ConsoleRuntimeConfig:
    // data_root, store_id, persistent_storage_bytes); call before the guest runs. The storage area reads
    // data_root and persistent_storage_bytes, the game-save area data_root; nothing reads store_id yet.
    void set_title_storage(TitleStorage storage);

    // True and `*out` = the area object (with one reference for the caller) when the pair is
    // implemented. False - `*out` untouched - when it is not.
    [[nodiscard]] bool query(const _GUID& provider, const _GUID& interface_id, void** out) noexcept;

    // Windows display power requests (screen timeout deferrals) currently held / ever created, by every
    // ConsoleServices of this process: what a test observes to see that a deferral reached Windows and
    // that closing it or ending the guest process released it.
    [[nodiscard]] static std::uint64_t display_power_requests_open() noexcept;
    [[nodiscard]] static std::uint64_t display_power_requests_created() noexcept;

    [[nodiscard]] ServiceStats stats() const;
    // "<area> method at table offset 0x.. not implemented" and the like, first-asked order, each once.
    [[nodiscard]] std::vector<std::string> gaps() const;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

}  // namespace pz::abi::console_services
