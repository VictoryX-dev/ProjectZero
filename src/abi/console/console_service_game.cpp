// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-064: the game area: the title's own id, which runtime areas exist, game invites and game events.
// Adapted to C++ from ReVIctory (GPL-3.0-or-later, commit 22c60db, crates/victory-hle/src/modules/
// xgame.rs: the object tables and the semantics of each method).
//
// Four objects are served, each under its own identifier pair (see console_services.cpp): the title
// object (0x18 title id), feature checks (0x18), invites (0x18 / 0x20 registration) and events (0x18
// write event).
//
// The title id is the one the title's own manifest states: the embedder reads MicrosoftGame.config
// (pz/abi/console_title.hpp) and passes the id in (ConsoleRuntimeConfig::title_id -> set_title_id);
// without one it is kDefaultTitleId, a neutral value of this runtime that belongs to no title.
// Feature checks answer for the runtime areas this runtime really serves (the numbers
// are those of the public feature list, in the order ReVIctory documents: async calls and providers
// 2 and 3, display 4, game 5, invites 6, game saves 7, game UI 8, networking 10, packages 11, persistent local storage 12, speech synthesis 13, system 15,
// task queues 16, users 18, game events 20); every other area
// answers "not available" so that a title does not call what is not there. Invites never arrive and
// events go nowhere offline: registering hands out a token and the callback never runs; a written
// event is accepted and dropped (there is no event sink to write it to).
//
// Not implemented (recorded as a gap when a title calls it): launching a new game (title object 0x20),
// which ends the process and starts another - this runtime has no relaunch. Every table slot beyond
// the ones above is a recorded gap too.

#include "console_service_internal.hpp"

namespace pz::abi::console_services::detail {

namespace {

// The runtime areas served, by feature number (see the file comment).
constexpr std::array<std::uint32_t, 15> kServedFeatures = {2u, 3u, 4u, 5u, 6u, 7u, 8u, 10u, 11u, 12u, 13u, 15u, 16u, 18u, 20u};

HRESULT WINAPI title_query_interface(void* self, const GUID* iid, void** out) noexcept {
    std::size_t n = 0;
    const GUID* const* known = game_title_iids(&n);
    return query_interface_impl(self, iid, out, known, n);
}

HRESULT WINAPI features_query_interface(void* self, const GUID* iid, void** out) noexcept {
    std::size_t n = 0;
    const GUID* const* known = game_features_iids(&n);
    return query_interface_impl(self, iid, out, known, n);
}

HRESULT WINAPI invites_query_interface(void* self, const GUID* iid, void** out) noexcept {
    std::size_t n = 0;
    const GUID* const* known = game_invites_iids(&n);
    return query_interface_impl(self, iid, out, known, n);
}

HRESULT WINAPI events_query_interface(void* self, const GUID* iid, void** out) noexcept {
    std::size_t n = 0;
    const GUID* const* known = game_events_iids(&n);
    return query_interface_impl(self, iid, out, known, n);
}

// Title 0x18 XGameGetXboxTitleId(out)
HRESULT WINAPI title_get_id(void* /*self*/, std::uint32_t* out) noexcept {
    ConsoleServices::Impl* const im = active();
    if (im == nullptr) {
        return kEUnexpected;
    }
    if (out == nullptr) {
        return kEInvalidArg;
    }
    std::uint32_t id = kDefaultTitleId;
    {
        std::lock_guard lk{im->mu};
        id = im->title_id;
    }
    *out = id;
    return S_OK;
}

// Features 0x18 XGameRuntimeIsFeatureAvailable(feature): returns a bool, not an HRESULT.
bool WINAPI features_is_available(void* /*self*/, std::uint32_t feature) noexcept {
    for (const std::uint32_t served : kServedFeatures) {
        if (served == feature) {
            return true;
        }
    }
    return false;
}

// Invites 0x18 XGameInviteRegisterForEvent(queue, context, callback, out token): no invite arrives
// offline, so the callback never runs.
HRESULT WINAPI invites_register(void* /*self*/, const void* /*queue*/, void* /*context*/, const void* /*callback*/,
                                std::uint64_t* out) noexcept {
    ConsoleServices::Impl* const im = active();
    if (im == nullptr) {
        return kEUnexpected;
    }
    if (out == nullptr) {
        return kEInvalidArg;
    }
    *out = im->next_token.fetch_add(1u, std::memory_order_relaxed);
    return S_OK;
}

// Invites 0x20 XGameInviteUnregisterForEvent(token, wait): true if `token` was handed out.
bool WINAPI invites_unregister(void* /*self*/, std::uint64_t token, bool /*wait*/) noexcept {
    ConsoleServices::Impl* const im = active();
    return im != nullptr && token != 0u && token < im->next_token.load(std::memory_order_relaxed);
}

// Events 0x18 XGameEventWrite(user, service config, session, name, dimensions, measurements):
// accepted and dropped (there is no event sink offline).
HRESULT WINAPI events_write(void* /*self*/, const void* /*user*/, const char* /*service_config*/, const char* /*session*/,
                            const char* /*name*/, const char* /*dimensions*/, const char* /*measurements*/) noexcept {
    return S_OK;
}

}  // namespace

const void* const* game_title_table() noexcept {
    static const std::array<const void*, kTableSlots> table = [] {
        auto t = all_missing<kAreaGameTitle>();
        t[0] = slot(&title_query_interface);
        t[1] = slot(&add_ref);
        t[2] = slot(&release);
        t[3] = slot(&title_get_id);  // 0x18; 0x20 (launch a new game) stays a recorded gap
        return t;
    }();
    return table.data();
}

const void* const* game_features_table() noexcept {
    static const std::array<const void*, kTableSlots> table = [] {
        auto t = all_missing<kAreaGameFeatures>();
        t[0] = slot(&features_query_interface);
        t[1] = slot(&add_ref);
        t[2] = slot(&release);
        t[3] = slot(&features_is_available);  // 0x18
        return t;
    }();
    return table.data();
}

const void* const* game_invites_table() noexcept {
    static const std::array<const void*, kTableSlots> table = [] {
        auto t = all_missing<kAreaGameInvites>();
        t[0] = slot(&invites_query_interface);
        t[1] = slot(&add_ref);
        t[2] = slot(&release);
        t[3] = slot(&invites_register);    // 0x18
        t[4] = slot(&invites_unregister);  // 0x20
        return t;
    }();
    return table.data();
}

const void* const* game_events_table() noexcept {
    static const std::array<const void*, kTableSlots> table = [] {
        auto t = all_missing<kAreaGameEvents>();
        t[0] = slot(&events_query_interface);
        t[1] = slot(&add_ref);
        t[2] = slot(&release);
        t[3] = slot(&events_write);  // 0x18
        return t;
    }();
    return table.data();
}

}  // namespace pz::abi::console_services::detail
