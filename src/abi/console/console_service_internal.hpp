// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// ADR-064: what the game-runtime service areas share inside pz_abi_console (not installed).
//
// Object and table conventions (ReVIctory, https://github.com/ReTerryDavis/ReVIctory, GPL-3.0-or-later,
// commit 22c60db, crates/victory-hle/src/modules/xgameruntime.rs `Object`, `Methods`, `missing`): an
// area object starts with a pointer to its function table; the table begins with IUnknown's three
// slots (QueryInterface 0x00, AddRef 0x08, Release 0x10) and the area's methods follow from 0x18.
// Adapted to C++: the object header is the one the graphics objects use (table pointer, a 32-bit
// field - here the area number - and a 32-bit reference count), and the reference count is real,
// although an area object lives until the guest process ends (ReVIctory's are static and count
// nothing). Each table is longer than the methods known, and every other slot is a recorded gap.
//
// Areas: console_service_tasks.cpp (task queues and async blocks), console_service_system.cpp (system
// and analytics), console_service_user.cpp (users, their gamertag and device objects),
// console_service_game.cpp (title id, feature checks, invites, game events), console_service_storage.cpp
// (persistent local storage), console_service_package.cpp (the title's own package) and
// console_service_gamesave.cpp (game saves), console_service_network.cpp (networking, offline),
// console_service_display.cpp (HDR mode and the screen timeout deferral), console_service_gameui.cpp (system dialogs: no UI is shown)
// and console_service_speech.cpp (speech synthesis: no voice, no audio). console_services.cpp has the identification of (provider,
// interface) pairs, the object headers and the gap record.

#include "console_services.hpp"

#include "pz/abi/game_ui_host.hpp"

#include <windows.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pz::abi::console_services {

// Where an area's object is handed out: its number is the object header's 32-bit field.
enum Area : std::uint32_t {
    kAreaTaskQueue = 0,
    kAreaSystem = 1,
    kAreaAnalytics = 2,
    kAreaUser = 3,
    kAreaUserGamertag = 4,
    kAreaUserDevices = 5,
    kAreaGameTitle = 6,
    kAreaGameFeatures = 7,
    kAreaGameInvites = 8,
    kAreaGameEvents = 9,
    kAreaStorage = 10,
    kAreaPackage = 11,
    kAreaGameSave = 12,
    kAreaNetworking = 13,
    kAreaDisplayHdr = 14,
    kAreaDisplayShell = 15,
    kAreaGameUi = 16,
    kAreaSpeech = 17,
    kAreas = 18
};
inline constexpr std::array<std::string_view, kAreas> kAreaNames = {
    "task queue", "system",        "analytics",  "user",        "user gamertag",
    "user devices", "game title", "game features", "game invites", "game events",
    "persistent local storage", "package", "game save", "networking", "display hdr", "display shell",
    "game ui", "speech synthesis"};

// Slots in every area table: IUnknown, the methods, and room after them, so that a call to a method
// beyond the known ones finds an explicit failure instead of memory past the table.
inline constexpr std::size_t kTableSlots = 48u;

struct ObjectHeader {
    const void* const* functions;
    std::uint32_t area;
    std::atomic<std::uint32_t> refs;
};
static_assert(sizeof(ObjectHeader) == 0x10);

// The state of the task-queue area (console_service_tasks.cpp); destroyed with ConsoleServices.
struct TaskQueueState;
struct TaskQueueStateDeleter {
    void operator()(TaskQueueState* s) const noexcept;
};

// The state of the game-save area (console_service_gamesave.cpp): the provider, container and update
// handles handed out; destroyed with ConsoleServices.
struct GameSaveState;
struct GameSaveStateDeleter {
    void operator()(GameSaveState* s) const noexcept;
};

// The state of the display area (console_service_display.cpp): the screen timeout deferrals held, each
// one a Windows power request. Destroying it releases every one still held.
struct DisplayState {
    std::mutex mu;  // leaf lock
    std::map<std::uint64_t, HANDLE> live{};
    std::uint64_t next_id{1u};
    DisplayState() = default;
    ~DisplayState();
    DisplayState(const DisplayState&) = delete;
    DisplayState& operator=(const DisplayState&) = delete;
};

// HRESULTs the areas answer with.
inline constexpr HRESULT kEPending = static_cast<HRESULT>(0x8000000Au);
inline constexpr HRESULT kEAbort = static_cast<HRESULT>(0x80004004u);
inline constexpr HRESULT kENotImpl = static_cast<HRESULT>(0x80004001u);
inline constexpr HRESULT kEInvalidArg = static_cast<HRESULT>(0x80070057u);
inline constexpr HRESULT kENotSufficientBuffer = static_cast<HRESULT>(0x8007007Au);
inline constexpr HRESULT kEIllegalMethodCall = static_cast<HRESULT>(0x8000000Eu);
inline constexpr HRESULT kEUnexpected = static_cast<HRESULT>(0x8000FFFFu);
inline constexpr HRESULT kEFail = static_cast<HRESULT>(0x80004005u);
// HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED): what the storage area answers when there is no storage.
inline constexpr HRESULT kENotSupported = static_cast<HRESULT>(0x80070032u);

// The title id the game area reports until set_title_id: this runtime's own neutral value, belonging
// to no title (a console title's real id comes from its manifest, which this runtime does not read).
inline constexpr std::uint32_t kDefaultTitleId = 0x5A000001u;

struct ConsoleServices::Impl {
    exec::HostImportRegistry* registry{nullptr};
    mutable std::mutex mu;  // leaf lock: never held while calling guest code or taking another lock
    ServiceStats stats{};
    std::vector<std::string> gaps{};
    ConsoleProfile profile{ConsoleProfile::SeriesX};
    // The title id the game area reports (set_title_id; a fixed neutral value until then).
    std::uint32_t title_id{kDefaultTitleId};
    // set_title_storage: the title's persistent data (the storage area; the package area reads none of it).
    TitleStorage storage{};
    // The guest process the areas run in (null: none); the package area reads the package folder
    // through its read-only file system, the storage area checks its folder against it.
    GuestProcessServices* process{nullptr};
    // Bytes in the package folder, counted on first use (console_service_package.cpp).
    std::optional<std::uint64_t> package_bytes{};
    // The one local user: its handle is the address of this storage (opaque to the guest). Each
    // ConsoleServices has its own, so a handle of an earlier guest process is not one of this run.
    std::array<std::uint64_t, 2> user_handle{};
    // Registration tokens handed out for change events and invites (never raised offline).
    std::atomic<std::uint64_t> next_token{1u};
    // One object per area, alive until this object is destroyed whatever the guest still holds.
    std::array<ObjectHeader, kAreas> objects{};
    std::unique_ptr<TaskQueueState, TaskQueueStateDeleter> tasks{};
    // The handles of the game-save area: a handle of an earlier guest process is not one of this run.
    std::unique_ptr<GameSaveState, GameSaveStateDeleter> game_saves{};
    // The screen timeout deferrals held (released when this object is destroyed, at guest exit).
    std::unique_ptr<DisplayState> display{};

    explicit Impl(GuestProcessServices* process);
    ~Impl();
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
};

namespace detail {

inline constexpr std::size_t kMaxGaps = 64u;

// The active instance (null outside a guest process).
ConsoleServices::Impl* active() noexcept;

// Counts one call that did not do its work and records `line` once (also as a compatibility
// diagnostic). Safe with any of this area's own locks held.
void gap(const std::string& line) noexcept;
void gap(ConsoleServices::Impl* im, const std::string& line) noexcept;
// A call to the unimplemented table slot `slot` of `area`.
void note_missing(std::uint32_t area, std::size_t slot) noexcept;

template <typename Fn>
const void* slot(Fn fn) noexcept {
    return reinterpret_cast<const void*>(fn);
}

// Every slot fails with E_NOTIMPL and is recorded. Wrong for a slot that returns a value instead of
// an HRESULT (as in ReVIctory's `missing`).
template <std::uint32_t A, std::size_t I>
HRESULT WINAPI missing(void* /*self*/) noexcept {
    note_missing(A, I);
    return kENotImpl;
}

template <std::uint32_t A, std::size_t... I>
std::array<const void*, sizeof...(I)> missing_table(std::index_sequence<I...>) noexcept {
    return {{slot(&missing<A, I>)...}};
}

// The area table with all slots failing, IUnknown filled in by the caller.
template <std::uint32_t A>
std::array<const void*, kTableSlots> all_missing() noexcept {
    return missing_table<A>(std::make_index_sequence<kTableSlots>{});
}

// IUnknown for an area object: AddRef / Release count; QueryInterface answers IUnknown and the
// area's own interface identifiers (areas that have several identifiers answer each of them).
ULONG WINAPI add_ref(void* self) noexcept;
ULONG WINAPI release(void* self) noexcept;
HRESULT query_interface_impl(void* self, const GUID* iid, void** out, const GUID* const* known, std::size_t count) noexcept;

inline bool same(const GUID& a, const GUID& b) noexcept {
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

// Tables (function-pointer arrays with static storage), one per area.
const void* const* task_queue_table() noexcept;
const void* const* system_table() noexcept;
const void* const* analytics_table() noexcept;
const void* const* user_table() noexcept;
const void* const* user_gamertag_table() noexcept;
const void* const* user_devices_table() noexcept;
const void* const* game_title_table() noexcept;
const void* const* game_features_table() noexcept;
const void* const* game_invites_table() noexcept;
const void* const* game_events_table() noexcept;
const void* const* storage_table() noexcept;
const void* const* package_table() noexcept;
const void* const* game_save_table() noexcept;
const void* const* networking_table() noexcept;
const void* const* display_hdr_table() noexcept;
const void* const* display_shell_table() noexcept;
const void* const* game_ui_table() noexcept;
// The game UI host (console_service_gameui.cpp), process-wide like the active ConsoleServices.
void game_ui_set_host(GameUiHost* host) noexcept;
void game_ui_shutdown() noexcept;
const void* const* speech_table() noexcept;

// The async-block protocol for areas other than the task-queue one (console_service_tasks.cpp): a call
// that is already over. `async_finished` begins a call on `block` that completes at once with `hr`
// (and, when `hr` succeeds, `size` bytes of result copied from `bytes`) through the block's
// completion port like any other; `async_get_result` / `async_get_result_size` are XAsyncGetResult /
// XAsyncGetResultSize for it. `identity` tells the area's calls apart: it must be the same address in
// both. Results are those of the task-queue methods (E_ILLEGAL_METHOD_CALL, E_INVALIDARG, ...).
HRESULT async_finished(void* block, const void* identity, HRESULT hr, const void* bytes, std::size_t size) noexcept;
HRESULT async_get_result(void* block, const void* identity, std::size_t buffer_size, void* buffer, std::size_t* used) noexcept;
HRESULT async_get_result_size(void* block, std::size_t* out) noexcept;

// A call that stays in flight until something outside the guest ends it (the game UI's dialogs: a person
// answers them). `async_pending` begins a call on `block` that completes only through
// `async_complete_pending` - from any thread - or XAsyncCancel / the title's own cancellation. `token`
// names the call to the hooks and to the completion (never a pointer: the area keeps its own record, and
// a hook finds nothing for a token that was dropped at guest exit). The hooks run on the thread that
// cancels, takes the result or ends the call; `get_result` writes the result into the title's buffer.
struct PendingHooks {
    void (*on_cancel)(std::uint64_t token) noexcept;
    void (*get_result)(std::uint64_t token, void* buffer) noexcept;
    void (*on_cleanup)(std::uint64_t token) noexcept;  // the call ended; the area drops its record
};
HRESULT async_pending(void* block, const void* identity, std::uint64_t token, const PendingHooks* hooks) noexcept;
// Ends the call `async_pending` began on `block` with `token`: `hr`, and `result_size` bytes for
// async_get_result when `hr` succeeds. False, nothing done, if that call is no longer in flight (it was
// cancelled or ended, or the block now belongs to another call).
bool async_complete_pending(void* block, std::uint64_t token, HRESULT hr, std::size_t result_size) noexcept;

// The task-queue area's state (console_service_tasks.cpp), made with ConsoleServices::Impl.
// `process` creates the provider threads of the thread-pool and serialized ports (may be null).
std::unique_ptr<TaskQueueState, TaskQueueStateDeleter> create_task_state(GuestProcessServices* process);

// The interface identifiers an area answers in QueryInterface.
const GUID* const* task_queue_iids(std::size_t* n) noexcept;
const GUID* const* system_iids(std::size_t* n) noexcept;
const GUID* const* analytics_iids(std::size_t* n) noexcept;
const GUID* const* user_iids(std::size_t* n) noexcept;
const GUID* const* user_gamertag_iids(std::size_t* n) noexcept;
const GUID* const* user_devices_iids(std::size_t* n) noexcept;
const GUID* const* game_title_iids(std::size_t* n) noexcept;
const GUID* const* game_features_iids(std::size_t* n) noexcept;
const GUID* const* game_invites_iids(std::size_t* n) noexcept;
const GUID* const* game_events_iids(std::size_t* n) noexcept;
const GUID* const* storage_iids(std::size_t* n) noexcept;
const GUID* const* package_iids(std::size_t* n) noexcept;
const GUID* const* game_save_iids(std::size_t* n) noexcept;
const GUID* const* networking_iids(std::size_t* n) noexcept;
const GUID* const* display_hdr_iids(std::size_t* n) noexcept;
const GUID* const* display_shell_iids(std::size_t* n) noexcept;
const GUID* const* game_ui_iids(std::size_t* n) noexcept;
const GUID* const* speech_iids(std::size_t* n) noexcept;

// The display area's state (console_service_display.cpp), made with ConsoleServices::Impl.
std::unique_ptr<DisplayState> create_display_state();

// The game-save area's state (console_service_gamesave.cpp), made with ConsoleServices::Impl.
std::unique_ptr<GameSaveState, GameSaveStateDeleter> create_game_save_state();

// A folder of the title under the embedder's data root: <data root>/<title id as 8 hex digits>/<leaf>
// (console_service_storage.cpp). `create` makes the folder; nothing is created otherwise, and never
// outside the data root. None: there is no data root. InsidePackage: the folder lies inside the title's
// package, which this runtime never writes. Failed: the folder could not be made or resolved.
enum class TitleFolder { None, InsidePackage, Failed, Ready };
TitleFolder title_folder(ConsoleServices::Impl* im, std::string_view leaf, bool create, std::filesystem::path* out);

// True if `child` is `root` or below it (both canonical, compared without case as the file system does).
bool path_inside(const std::filesystem::path& child, const std::filesystem::path& root);

// Writes `text` and a NUL into the guest's `size`-byte buffer and the bytes used through `used`
// (xgameruntime.rs `put_string`): E_NOT_SUFFICIENT_BUFFER, buffer and `used` untouched, if it does
// not fit.
HRESULT put_string(std::string_view text, std::size_t size, char* buffer, std::size_t* used) noexcept;

// A title id as eight upper-case hex digits: the name of its folder under the data root and the
// identifier of its package (ReVIctory: `{:08X}`).
std::string title_id_text(std::uint32_t title_id);

}  // namespace detail

}  // namespace pz::abi::console_services
