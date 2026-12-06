// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-064: the user area (XUser): one fixed, neutral, offline local user, signed in, never a guest,
// holding every privilege. Adapted to C++ from ReVIctory (GPL-3.0-or-later, commit 22c60db,
// crates/victory-hle/src/modules/xuser.rs: the object tables, the identity constants and the
// semantics of each method; not its save-profile registry, account picker overlay or input polling).
//
// Three objects are served: the main user object (slots 0x18..0x110), the gamertag object (one getter,
// the same one the main object has at 0x78) and the user-devices object (association of an input
// device with a user, 0x18..0x28).
//
// The identity is this runtime's own and never read from the host: the Windows user name, the machine
// name and every other personal datum are out of reach of this file. The values are those ReVIctory
// serves: xuid 0x0009000000000001, local id 1, gamertag "Player", adult age group, state signed in.
// A user handle is the address of storage owned by the ConsoleServices (Impl::user_handle), opaque to
// the guest; there is exactly one user, so duplicating a handle returns the same handle and closing
// one frees nothing. A handle that is not that one (null, stale from another run, garbage) fails with
// E_INVALIDARG - the model quietly maps it to the active user; this runtime does not guess.
//
// Adding a user (0x38) completes through the async-block protocol of the task-queue area, with the
// user's handle as result: there is no account picker to show, so every option set (silent, allowing
// UI, interactive) yields the one user. Privilege resolution (0xa8) completes at once with success
// because every privilege is held (check_privilege answers "granted, no deny reason"). Token and
// signature requests (0xb8) complete with the documented "failed to get token" error: tokens come from
// the service and this runtime is offline. Change events (0x108) and device association events
// (device object 0x20) are registrations for events nothing raises offline; they hand out a token and
// the callback never runs.
//
// Not implemented (recorded as gaps when a title calls them): maximum users (0x30), the gamer picture
// calls (0x80..0x90), the UTF-16 token calls (0xd0..0xe0), issue resolution (0xe8..0x100); in the
// devices object, any slot beyond 0x28.

#include "console_service_internal.hpp"

namespace pz::abi::console_services::detail {

namespace {

// xuser.rs: the identity constants.
constexpr std::uint64_t kXuid = 0x0009000000000001ull;
constexpr std::uint64_t kLocalId = 1ull;
constexpr std::string_view kGamertag = "Player";

// "No such user" (xuser.rs `USER_NOT_FOUND`, 0x89245104) and "failed to get token" (0x89245111).
constexpr HRESULT kUserNotFound = static_cast<HRESULT>(0x89245104u);
constexpr HRESULT kFailedToGetToken = static_cast<HRESULT>(0x89245111u);

constexpr std::uint32_t kStateSignedIn = 0u;
constexpr std::uint32_t kAgeGroupAdult = 3u;
constexpr std::uint32_t kGamertagModernSuffix = 2u;  // XUserGamertagComponent: this user has no suffix

// Identities of the calls, for the async-block protocol (the address is what counts).
char g_add_identity = 0;
char g_resolve_identity = 0;
char g_token_identity = 0;

template <typename T>
HRESULT put(T* out, T value) noexcept {
    if (out == nullptr) {
        return kEInvalidArg;
    }
    *out = value;
    return S_OK;
}

// The one user's handle, or null when the area is not active.
const void* user_handle() noexcept {
    ConsoleServices::Impl* const im = active();
    return im != nullptr ? static_cast<const void*>(im->user_handle.data()) : nullptr;
}

// True if `handle` is the handle of the one user.
bool is_user(const void* handle) noexcept {
    const void* const mine = user_handle();
    return mine != nullptr && handle == mine;
}

// ---- the main object --------------------------------------------------------------------------------

HRESULT WINAPI user_query_interface(void* self, const GUID* iid, void** out) noexcept {
    std::size_t n = 0;
    const GUID* const* known = user_iids(&n);
    return query_interface_impl(self, iid, out, known, n);
}

// 0x18 XUserDuplicateHandle(user, out handle)
HRESULT WINAPI user_duplicate(void* /*self*/, const void* user, const void** out) noexcept {
    if (!is_user(user)) {
        return kEInvalidArg;
    }
    return put<const void*>(out, user);
}

// 0x20 XUserCloseHandle(user): one user, nothing to free.
void WINAPI user_close(void* /*self*/, const void* /*user*/) noexcept {}

// 0x28 XUserCompare(a, b): 0 when both are the same user (handles are the user's address).
std::int32_t WINAPI user_compare(void* /*self*/, const void* a, const void* b) noexcept {
    return a == b ? 0 : 1;
}

// 0x38 XUserAddAsync(options, block)
HRESULT WINAPI user_add_async(void* /*self*/, std::uint32_t /*options*/, void* block) noexcept {
    const void* const handle = user_handle();
    if (handle == nullptr) {
        return kEUnexpected;
    }
    return async_finished(block, &g_add_identity, S_OK, &handle, sizeof(handle));
}

// 0x40 XUserAddResult(block, out handle)
HRESULT WINAPI user_add_result(void* /*self*/, void* block, const void** out) noexcept {
    if (out == nullptr) {
        return kEInvalidArg;
    }
    return async_get_result(block, &g_add_identity, sizeof(*out), out, nullptr);
}

// 0x48 XUserGetLocalId(user, out)
HRESULT WINAPI user_get_local_id(void* /*self*/, const void* user, std::uint64_t* out) noexcept {
    if (!is_user(user)) {
        return kEInvalidArg;
    }
    return put<std::uint64_t>(out, kLocalId);
}

// 0x50 XUserFindUserByLocalId(id, out handle)
HRESULT WINAPI user_find_by_local_id(void* /*self*/, std::uint64_t id, const void** out) noexcept {
    return id == kLocalId ? put<const void*>(out, user_handle()) : kUserNotFound;
}

// 0x58 XUserGetId(user, out xuid)
HRESULT WINAPI user_get_id(void* /*self*/, const void* user, std::uint64_t* out) noexcept {
    if (!is_user(user)) {
        return kEInvalidArg;
    }
    return put<std::uint64_t>(out, kXuid);
}

// 0x60 XUserFindUserById(xuid, out handle)
HRESULT WINAPI user_find_by_id(void* /*self*/, std::uint64_t id, const void** out) noexcept {
    return id == kXuid ? put<const void*>(out, user_handle()) : kUserNotFound;
}

// 0x68 XUserGetIsGuest(user, out bool)
HRESULT WINAPI user_get_is_guest(void* /*self*/, const void* user, bool* out) noexcept {
    if (!is_user(user)) {
        return kEInvalidArg;
    }
    return put<bool>(out, false);
}

// 0x70 XUserGetState(user, out state): 0 is signed in.
HRESULT WINAPI user_get_state(void* /*self*/, const void* user, std::uint32_t* out) noexcept {
    if (!is_user(user)) {
        return kEInvalidArg;
    }
    return put<std::uint32_t>(out, kStateSignedIn);
}

// 0x78 on the main object, 0x18 on the gamertag object: XUserGetGamertag(user, component, size,
// buffer, out used). The modern suffix is empty (no suffix); every other component is the gamertag.
HRESULT WINAPI user_get_gamertag(void* /*self*/, const void* user, std::uint32_t component, std::size_t size, char* buffer,
                                 std::size_t* used) noexcept {
    if (!is_user(user)) {
        return kEInvalidArg;
    }
    return put_string(component == kGamertagModernSuffix ? std::string_view{} : kGamertag, size, buffer, used);
}

// 0x98 XUserGetAgeGroup(user, out): 3 is adult.
HRESULT WINAPI user_get_age_group(void* /*self*/, const void* user, std::uint32_t* out) noexcept {
    if (!is_user(user)) {
        return kEInvalidArg;
    }
    return put<std::uint32_t>(out, kAgeGroupAdult);
}

// 0xa0 XUserCheckPrivilege(user, options, privilege, out has, out deny reason): every privilege is
// held, deny reason 0 (none).
HRESULT WINAPI user_check_privilege(void* /*self*/, const void* user, std::uint32_t /*options*/, std::uint32_t /*privilege*/,
                                    bool* has, std::uint32_t* reason) noexcept {
    if (!is_user(user)) {
        return kEInvalidArg;
    }
    if (reason != nullptr) {
        *reason = 0u;
    }
    return put<bool>(has, true);
}

// 0xa8 XUserResolvePrivilegeWithUiAsync(user, options, privilege, block): nothing to resolve.
HRESULT WINAPI user_resolve_privilege_async(void* /*self*/, const void* user, std::uint32_t /*options*/,
                                            std::uint32_t /*privilege*/, void* block) noexcept {
    if (!is_user(user)) {
        return kEInvalidArg;
    }
    return async_finished(block, &g_resolve_identity, S_OK, nullptr, 0u);
}

// 0xb0 XUserResolvePrivilegeWithUiResult(block)
HRESULT WINAPI user_resolve_privilege_result(void* /*self*/, void* block) noexcept {
    return async_get_result(block, &g_resolve_identity, 0u, nullptr, nullptr);
}

// 0xb8 XUserGetTokenAndSignatureAsync(user, options, method, url, header count, headers, body size,
// body, block): offline, so the call fails the way a title without service access sees it.
HRESULT WINAPI user_token_async(void* /*self*/, const void* user, std::uint32_t /*options*/, const char* /*method*/,
                                const char* /*url*/, std::size_t /*header_count*/, const void* /*headers*/,
                                std::size_t /*body_size*/, const void* /*body*/, void* block) noexcept {
    if (!is_user(user)) {
        return kEInvalidArg;
    }
    return async_finished(block, &g_token_identity, kFailedToGetToken, nullptr, 0u);
}

// 0xc0 XUserGetTokenAndSignatureResultSize(block, out size)
HRESULT WINAPI user_token_size(void* /*self*/, void* block, std::size_t* out) noexcept {
    return async_get_result_size(block, out);
}

// 0xc8 XUserGetTokenAndSignatureResult(block, size, buffer, out data, out used)
HRESULT WINAPI user_token_result(void* /*self*/, void* block, std::size_t size, void* buffer, const void** /*data*/,
                                 std::size_t* used) noexcept {
    return async_get_result(block, &g_token_identity, size, buffer, used);
}

// 0x108 / device 0x20: a registration for events nothing raises offline (xuser.rs `register`): the
// callback never runs. Tokens count up from 1 for this ConsoleServices.
HRESULT WINAPI user_register_event(void* /*self*/, const void* /*queue*/, void* /*context*/, const void* /*callback*/,
                                   std::uint64_t* out) noexcept {
    ConsoleServices::Impl* const im = active();
    if (im == nullptr) {
        return kEUnexpected;
    }
    return put<std::uint64_t>(out, im->next_token.fetch_add(1u, std::memory_order_relaxed));
}

// 0x110 / device 0x28: true if `token` was handed out by a registration.
bool WINAPI user_unregister_event(void* /*self*/, std::uint64_t token, bool /*wait*/) noexcept {
    ConsoleServices::Impl* const im = active();
    return im != nullptr && token != 0u && token < im->next_token.load(std::memory_order_relaxed);
}

// ---- the gamertag and devices objects -----------------------------------------------------------------

HRESULT WINAPI gamertag_query_interface(void* self, const GUID* iid, void** out) noexcept {
    std::size_t n = 0;
    const GUID* const* known = user_gamertag_iids(&n);
    return query_interface_impl(self, iid, out, known, n);
}

HRESULT WINAPI devices_query_interface(void* self, const GUID* iid, void** out) noexcept {
    std::size_t n = 0;
    const GUID* const* known = user_devices_iids(&n);
    return query_interface_impl(self, iid, out, known, n);
}

// Devices 0x18 XUserFindForDevice(device, out handle): no input device belongs to a user.
HRESULT WINAPI devices_find_for_device(void* /*self*/, const void* /*device*/, const void** /*out*/) noexcept {
    return kUserNotFound;
}

}  // namespace

const void* const* user_table() noexcept {
    static const std::array<const void*, kTableSlots> table = [] {
        auto t = all_missing<kAreaUser>();
        t[0] = slot(&user_query_interface);
        t[1] = slot(&add_ref);
        t[2] = slot(&release);
        t[3] = slot(&user_duplicate);                  // 0x18
        t[4] = slot(&user_close);                      // 0x20
        t[5] = slot(&user_compare);                    // 0x28
        t[7] = slot(&user_add_async);                  // 0x38
        t[8] = slot(&user_add_result);                 // 0x40
        t[9] = slot(&user_get_local_id);               // 0x48
        t[10] = slot(&user_find_by_local_id);          // 0x50
        t[11] = slot(&user_get_id);                    // 0x58
        t[12] = slot(&user_find_by_id);                // 0x60
        t[13] = slot(&user_get_is_guest);              // 0x68
        t[14] = slot(&user_get_state);                 // 0x70
        t[15] = slot(&user_get_gamertag);              // 0x78
        t[19] = slot(&user_get_age_group);             // 0x98
        t[20] = slot(&user_check_privilege);           // 0xa0
        t[21] = slot(&user_resolve_privilege_async);   // 0xa8
        t[22] = slot(&user_resolve_privilege_result);  // 0xb0
        t[23] = slot(&user_token_async);               // 0xb8
        t[24] = slot(&user_token_size);                // 0xc0
        t[25] = slot(&user_token_result);              // 0xc8
        t[33] = slot(&user_register_event);            // 0x108
        t[34] = slot(&user_unregister_event);          // 0x110
        return t;
    }();
    return table.data();
}

const void* const* user_gamertag_table() noexcept {
    static const std::array<const void*, kTableSlots> table = [] {
        auto t = all_missing<kAreaUserGamertag>();
        t[0] = slot(&gamertag_query_interface);
        t[1] = slot(&add_ref);
        t[2] = slot(&release);
        t[3] = slot(&user_get_gamertag);  // 0x18
        return t;
    }();
    return table.data();
}

const void* const* user_devices_table() noexcept {
    static const std::array<const void*, kTableSlots> table = [] {
        auto t = all_missing<kAreaUserDevices>();
        t[0] = slot(&devices_query_interface);
        t[1] = slot(&add_ref);
        t[2] = slot(&release);
        t[3] = slot(&devices_find_for_device);  // 0x18
        t[4] = slot(&user_register_event);      // 0x20 device association changed
        t[5] = slot(&user_unregister_event);    // 0x28
        return t;
    }();
    return table.data();
}

}  // namespace pz::abi::console_services::detail
