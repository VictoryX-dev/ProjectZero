// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-064: the system and analytics areas (console identity and sandbox; how analytics describe the
// device). Adapted to C++ from ReVIctory (GPL-3.0-or-later, commit 22c60db,
// crates/victory-hle/src/modules/xsystem.rs, the object tables only): the model has three string
// getters for the console, the sandbox and the device, and one analytics call.
//
// Every value is a constant of this runtime, not something read from the host: the answers describe
// the emulated offline retail console of the chosen profile (default Series X), never the machine
// the runtime runs on or its user. Not served (recorded as gaps when a title calls the slots, or
// outside this area): the device type a title reads from the registry value "ConsoleMode" (advapi32,
// not an area - xsystem.rs `device_type`), time and locale (the model has no such area methods).

#include "console_service_internal.hpp"

namespace pz::abi::console_services::detail {

namespace {

// 38 characters (39 bytes with the NUL): the console identifier. Fixed: this runtime has one
// emulated console and no hardware identity to report (xsystem.rs `CONSOLE_ID`).
constexpr std::string_view kConsoleId = "00000000000000000000000000000000000001";
// The sandbox of a retail console (xsystem.rs `SANDBOX`).
constexpr std::string_view kSandboxId = "RETAIL";
// Base64 of 32 bytes (44 characters, 45 with the NUL): the device identifier. Fixed and the same for
// every title and every run; it names no real device (xsystem.rs `DEVICE_ID` is a fixed value too;
// the bytes are this runtime's own, the ASCII text "Project Zero emulated device id!").
constexpr std::string_view kDeviceId = "UHJvamVjdCBaZXJvIGVtdWxhdGVkIGRldmljZSBpZCE=";

struct Version {
    std::uint16_t major;
    std::uint16_t minor;
    std::uint16_t build;
    std::uint16_t revision;
};

// xsystem.rs `AnalyticsInfo`: two versions, then the device family and form as NUL-terminated text.
struct AnalyticsInfo {
    Version os;
    Version hosting_os;
    char family[64];
    char form[64];
};
static_assert(sizeof(AnalyticsInfo) == 0x90);

// xsystem.rs `OS`: the version number an offline retail console reports. Fixed (10.0.22000.0).
constexpr Version kOsVersion = {10u, 0u, 22000u, 0u};

// 0x18 (the older table): the console identifier.
HRESULT WINAPI system_console_id(void* /*self*/, std::size_t size, char* buffer, std::size_t* used) noexcept {
    return put_string(kConsoleId, size, buffer, used);
}

// 0x20: the sandbox identifier.
HRESULT WINAPI system_sandbox_id(void* /*self*/, std::size_t size, char* buffer, std::size_t* used) noexcept {
    return put_string(kSandboxId, size, buffer, used);
}

// 0x28: the device identifier.
HRESULT WINAPI system_device_id(void* /*self*/, std::size_t size, char* buffer, std::size_t* used) noexcept {
    return put_string(kDeviceId, size, buffer, used);
}

HRESULT WINAPI system_query_interface(void* self, const GUID* iid, void** out) noexcept {
    std::size_t n = 0;
    const GUID* const* known = system_iids(&n);
    return query_interface_impl(self, iid, out, known, n);
}

HRESULT WINAPI analytics_query_interface(void* self, const GUID* iid, void** out) noexcept {
    std::size_t n = 0;
    const GUID* const* known = analytics_iids(&n);
    return query_interface_impl(self, iid, out, known, n);
}

// 0x18: a struct this large comes back through the caller's buffer, whose address is also the return
// value (xsystem.rs `analytics_info`).
AnalyticsInfo* WINAPI analytics_info(void* self, AnalyticsInfo* out) noexcept {
    if (out == nullptr) {
        return nullptr;
    }
    ConsoleProfile profile = ConsoleProfile::SeriesX;
    if (ConsoleServices::Impl* const im = active(); im != nullptr) {
        std::lock_guard lk{im->mu};
        profile = im->profile;
    }
    (void)self;
    AnalyticsInfo info{};
    info.os = kOsVersion;
    info.hosting_os = kOsVersion;
    constexpr std::string_view family = "Xbox";
    const std::string_view form = profile == ConsoleProfile::SeriesS ? "Xbox Series S" : "Xbox Series X";
    std::memcpy(info.family, family.data(), family.size());
    std::memcpy(info.form, form.data(), form.size());
    std::memcpy(out, &info, sizeof(info));
    return out;
}

}  // namespace

const void* const* system_table() noexcept {
    static const std::array<const void*, kTableSlots> table = [] {
        auto t = all_missing<kAreaSystem>();
        t[0] = slot(&system_query_interface);
        t[1] = slot(&add_ref);
        t[2] = slot(&release);
        t[3] = slot(&system_console_id);  // 0x18
        t[4] = slot(&system_sandbox_id);  // 0x20
        t[5] = slot(&system_device_id);   // 0x28
        return t;
    }();
    return table.data();
}

const void* const* analytics_table() noexcept {
    static const std::array<const void*, kTableSlots> table = [] {
        auto t = all_missing<kAreaAnalytics>();
        t[0] = slot(&analytics_query_interface);
        t[1] = slot(&add_ref);
        t[2] = slot(&release);
        t[3] = slot(&analytics_info);  // 0x18
        return t;
    }();
    return table.data();
}

}  // namespace pz::abi::console_services::detail
