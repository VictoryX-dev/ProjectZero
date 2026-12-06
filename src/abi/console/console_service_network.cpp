// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-064: the networking area: the connectivity hint and the title's network queries as an offline
// console answers them. Adapted to C++ from ReVIctory (GPL-3.0-or-later, commit 22c60db,
// crates/victory-hle/src/modules/xnetworking.rs: the object table and the semantics of each method).
//
// This runtime is offline by design in this increment, and this area says so truthfully. It makes no
// network call, resolves no name and does not look at the host's real network state (which is not the
// console's anyway): every answer is a fixed statement of "the Xbox network is not reachable".
//
// Implemented (one object, asked under the provider's id as interface id and under the interface id a
// title of 2026 asks):
//   0x78 connectivity hint: level 1 = None ("no connectivity" in the public XNetworkingConnectivityLevelHint:
//        Unknown 0, None 1, LocalAccess 2, InternetAccess 3, ConstrainedInternetAccess 4), cost 0 (unknown),
//        interface type 0, initialized true, no data-limit flag, not roaming. Not LocalAccess: that would claim
//        a local network the runtime does not model. Initialized is true because the stack is up (titles wait
//        for that) - it just reaches nothing.
//   0x80 / 0x88 hint-changed registration and unregistration, 0x30 / 0x38 the same for the preferred local
//        UDP port: a registration hands out a token and the callback never runs, because nothing about the
//        offline state ever changes; unregistration is true for a token that was handed out.
//   0x18 / 0x20 / 0x28 preferred local UDP multiplayer port, blocking and as an async call: 3074, the
//        documented default of the platform, a fixed value (nothing is bound or opened).
// Failing with the documented network error HRESULT_FROM_WIN32(ERROR_NETWORK_UNREACHABLE), each recorded once
// as a gap (what a title asks needs the Xbox network service, which a connected console would use):
//   0x40 / 0x58 security information for a URL (the title's allow list comes from the service; the call
//        completes at once with the failure, in the ASCII and UTF-16 forms; 0x48 / 0x60 size and 0x50 / 0x68
//        result report the same failure), 0x70 certificate verification (no security information can exist,
//        so no certificate passes).
// Every other slot is a recorded gap.

#include "console_service_internal.hpp"

namespace pz::abi::console_services::detail {

namespace {

// HRESULT_FROM_WIN32(ERROR_NETWORK_UNREACHABLE)
constexpr HRESULT kNetworkUnreachable = static_cast<HRESULT>(0x800704CFu);
// The documented default of the preferred local UDP multiplayer port.
constexpr std::uint16_t kUdpPort = 3074u;

// XNetworkingConnectivityLevelHint::None
constexpr std::uint32_t kLevelNone = 1u;

struct ConnectivityHint {
    std::uint32_t level;
    std::uint32_t cost;
    std::uint32_t interface_type;
    std::uint8_t initialized;
    std::uint8_t approaching_data_limit;
    std::uint8_t over_data_limit;
    std::uint8_t roaming;
};
static_assert(sizeof(ConnectivityHint) == 16u);

// Tell the calls on one async block apart.
const char g_port_identity = 0;
const char g_security_identity = 0;

HRESULT WINAPI net_query_interface(void* self, const GUID* iid, void** out) noexcept {
    std::size_t n = 0;
    const GUID* const* known = networking_iids(&n);
    return query_interface_impl(self, iid, out, known, n);
}

// 0x18 (blocking form of the preferred local UDP port)
HRESULT WINAPI net_udp_port(void* /*self*/, std::uint16_t* out) noexcept {
    if (out == nullptr) {
        return kEInvalidArg;
    }
    *out = kUdpPort;
    return S_OK;
}

// 0x20 (async form: begins and completes at once)
HRESULT WINAPI net_udp_port_async(void* /*self*/, void* block) noexcept {
    const std::uint16_t port = kUdpPort;
    return async_finished(block, &g_port_identity, S_OK, &port, sizeof(port));
}

// 0x28
HRESULT WINAPI net_udp_port_result(void* /*self*/, void* block, std::uint16_t* out) noexcept {
    return async_get_result(block, &g_port_identity, sizeof(*out), out, nullptr);
}

// 0x30 / 0x80 register(queue, context, callback, out token): nothing changes offline, so the callback
// never runs.
HRESULT WINAPI net_register(void* /*self*/, const void* /*queue*/, void* /*context*/, const void* /*callback*/,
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

// 0x38 / 0x88 unregister(token, wait): true if `token` was handed out.
bool WINAPI net_unregister(void* /*self*/, std::uint64_t token, bool /*wait*/) noexcept {
    ConsoleServices::Impl* const im = active();
    return im != nullptr && token != 0u && token < im->next_token.load(std::memory_order_relaxed);
}

// 0x40 / 0x58 security information for a URL, ASCII and UTF-16 forms: needs the Xbox network service.
HRESULT security_info_begin(void* block) noexcept {
    gap("networking security information: needs the Xbox network service, not reachable offline");
    return async_finished(block, &g_security_identity, kNetworkUnreachable, nullptr, 0u);
}
HRESULT WINAPI net_security_info_async(void* /*self*/, const char* /*url*/, void* block) noexcept {
    return security_info_begin(block);
}
HRESULT WINAPI net_security_info_utf16_async(void* /*self*/, const wchar_t* /*url*/, void* block) noexcept {
    return security_info_begin(block);
}

// 0x48 / 0x60 size
HRESULT WINAPI net_security_info_size(void* /*self*/, void* block, std::size_t* out) noexcept {
    return async_get_result_size(block, out);
}

// 0x50 / 0x68 result(block, size, used, buffer, info)
HRESULT WINAPI net_security_info_result(void* /*self*/, void* block, std::size_t size, std::size_t* used, void* buffer,
                                        const void** /*info*/) noexcept {
    return async_get_result(block, &g_security_identity, size, buffer, used);
}

// 0x70 certificate verification: no security information exists offline, so no certificate passes.
HRESULT WINAPI net_verify_certificate(void* /*self*/, void* /*request*/, const void* /*info*/) noexcept {
    gap("networking certificate verification: no security information exists offline, no certificate passes");
    return kNetworkUnreachable;
}

// 0x78 connectivity hint
HRESULT WINAPI net_connectivity_hint(void* /*self*/, ConnectivityHint* out) noexcept {
    if (out == nullptr) {
        return kEInvalidArg;
    }
    *out = ConnectivityHint{kLevelNone, 0u, 0u, 1u, 0u, 0u, 0u};
    return S_OK;
}

}  // namespace

const void* const* networking_table() noexcept {
    static const std::array<const void*, kTableSlots> table = [] {
        auto t = all_missing<kAreaNetworking>();
        t[0] = slot(&net_query_interface);
        t[1] = slot(&add_ref);
        t[2] = slot(&release);
        t[3] = slot(&net_udp_port);                // 0x18
        t[4] = slot(&net_udp_port_async);          // 0x20
        t[5] = slot(&net_udp_port_result);         // 0x28
        t[6] = slot(&net_register);                // 0x30 port changed (never)
        t[7] = slot(&net_unregister);              // 0x38
        t[8] = slot(&net_security_info_async);     // 0x40
        t[9] = slot(&net_security_info_size);      // 0x48
        t[10] = slot(&net_security_info_result);   // 0x50
        t[11] = slot(&net_security_info_utf16_async);  // 0x58
        t[12] = slot(&net_security_info_size);     // 0x60
        t[13] = slot(&net_security_info_result);   // 0x68
        t[14] = slot(&net_verify_certificate);     // 0x70
        t[15] = slot(&net_connectivity_hint);      // 0x78
        t[16] = slot(&net_register);               // 0x80 hint changed (never)
        t[17] = slot(&net_unregister);             // 0x88
        return t;
    }();
    return table.data();
}

}  // namespace pz::abi::console_services::detail
