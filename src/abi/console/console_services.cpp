// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-064: game-runtime service areas (see console_services.hpp): which (provider, interface) pairs are
// implemented, the area objects and their IUnknown, and the record of what is not implemented.
//
// Areas are identified as ReVIctory does (crates/victory-hle/src/modules/xgameruntime.rs `AREAS`,
// `QueryApiImpl`): by the (provider, interface) identifier pair the title's stub asks for; the pairs
// are in this file's table below (the area files hold the methods).
//
// The user and game areas (ReVIctory xuser.rs `PROVIDER`, `IID`, `GAMERTAG_IID`, `DEVICE_PROVIDER`,
// `DEVICE_IID`; xgame.rs `TITLE_PROVIDER`, `TITLE_IID`, `FEATURES`, `INVITES`, `EVENTS`) are several
// objects each: the user provider answers its main object for two pairs (the interface id, and its own
// provider id as the title of 2026 asks), a gamertag object, and a devices object under a second
// provider; the game area is four objects (title id, feature checks, invites, events), the last three
// asked by their own identifier as provider and interface.
//
// The storage area (storage.rs `PROVIDER`, `IID`, `IID_2026`) answers its object for the interface id
// and for the one the title of 2026 asks; the package area (xpackage.rs `PROVIDER`, `IID_2026`) for
// one pair. The game-save area (xgamesave.rs `PROVIDER`, `IID_2026`) answers its object for the
// provider id as interface id and for the one the title of 2026 asks. The networking area (xnetworking.rs
// `PROVIDER`, `IID_2026`) is answered the same way; the display area (display.rs `HDR_PROVIDER`, `HDR_IID`,
// `SHELL`) is two objects: HDR mode under its own provider and interface, the shell under one identifier
// as provider and interface (the capture object of display.rs is not served). The game UI area (xgameui.rs
// `PROVIDER`, `IID_2026`) and the speech synthesis area (speech.rs `PROVIDER`, `IID`: the accessibility object)
// answer one pair each.

#include "console_service_internal.hpp"

#include <algorithm>
#include <cstdio>
#include <iterator>
#include <new>

#include "pz/core/compatibility_diagnostics.hpp"

namespace pz::abi::console_services {

namespace {

std::atomic<ConsoleServices::Impl*> g_active{nullptr};

constexpr std::string_view kSubsystem = "pz.abi.console";

// The identifier pairs an area answers (xgameruntime.rs: the task-queue provider's id is also its
// interface id; the system area answers two interface ids of one provider with the same table; the
// analytics provider's id is also its interface id).
constexpr GUID kTaskQueueProvider = {0x073b7dcbu, 0x1fcfu, 0x4030u, {0x94u, 0xbeu, 0xe3u, 0xc9u, 0xebu, 0x62u, 0x34u, 0x28u}};
constexpr GUID kSystemProvider = {0xe349bd1au, 0xfc20u, 0x4e40u, {0xb9u, 0x9cu, 0x41u, 0x78u, 0xccu, 0x6bu, 0x40u, 0x9fu}};
constexpr GUID kSystemInterfaceA = {0x6fd71f09u, 0x7513u, 0x49f0u, {0x89u, 0xbcu, 0xbfu, 0xafu, 0x5du, 0xf6u, 0xf8u, 0x52u}};
constexpr GUID kSystemInterfaceB = {0x1861cf2eu, 0xe18bu, 0x4834u, {0xa9u, 0xf5u, 0xb4u, 0xa4u, 0xe6u, 0xefu, 0xb4u, 0xcfu}};
constexpr GUID kAnalyticsProvider = {0xb884675du, 0xb738u, 0x4a9cu, {0x81u, 0x5du, 0x9au, 0x9au, 0x1eu, 0x0cu, 0x6cu, 0x9bu}};
constexpr GUID kUserProvider = {0x01acd177u, 0x91f9u, 0x4763u, {0xa3u, 0x8eu, 0xccu, 0xbbu, 0x55u, 0xceu, 0x32u, 0xe0u}};
constexpr GUID kUserInterface = {0xeb9bf948u, 0x18dcu, 0x4d82u, {0xbbu, 0xccu, 0x40u, 0xe0u, 0xa8u, 0x09u, 0xc4u, 0xc0u}};
constexpr GUID kUserGamertagInterface = {0xcef4fac0u, 0x7676u, 0x4a94u, {0xa1u, 0x19u, 0x4cu, 0x43u, 0xf9u, 0xebu, 0x5bu, 0x74u}};
constexpr GUID kUserDevicesProvider = {0x7d824997u, 0x10dcu, 0x45abu, {0x86u, 0xb7u, 0x27u, 0x37u, 0x76u, 0x7cu, 0x0bu, 0xf1u}};
constexpr GUID kUserDevicesInterface = {0x0cc6a956u, 0xe7e1u, 0x4fdfu, {0x93u, 0x41u, 0x9du, 0x5du, 0xa6u, 0x49u, 0xebu, 0xc8u}};
constexpr GUID kGameTitleProvider = {0x973a344eu, 0x24bfu, 0x4d0fu, {0x84u, 0x57u, 0x56u, 0xc5u, 0x34u, 0x89u, 0x2bu, 0x29u}};
constexpr GUID kGameTitleInterface = {0x2549f142u, 0x6419u, 0x4a06u, {0x97u, 0xb5u, 0x93u, 0x1au, 0xabu, 0x7cu, 0x2fu, 0x34u}};
constexpr GUID kGameFeatures = {0x8836fe87u, 0xedb9u, 0x4fe3u, {0x8du, 0xadu, 0x05u, 0xf0u, 0xd2u, 0xcdu, 0x5bu, 0x40u}};
constexpr GUID kGameInvites = {0x0651aae2u, 0x4012u, 0x4077u, {0xbfu, 0x84u, 0x8bu, 0x90u, 0x97u, 0x09u, 0x0eu, 0x2cu}};
constexpr GUID kGameEvents = {0xbbfbdcc7u, 0xbfe7u, 0x409bu, {0xa5u, 0xcau, 0xedu, 0xf0u, 0x54u, 0x96u, 0x0bu, 0x4du}};
constexpr GUID kStorageProvider = {0xf4faf4d4u, 0x2d04u, 0x4fceu, {0xb3u, 0xe0u, 0x47u, 0x4au, 0x71u, 0x3au, 0x3eu, 0x84u}};
constexpr GUID kStorageInterface = {0xd29411dfu, 0x0794u, 0x4553u, {0x8bu, 0x27u, 0x95u, 0xfcu, 0x02u, 0xd0u, 0xf7u, 0x5du}};
constexpr GUID kStorageInterface2026 = {0x41a4e10cu, 0x5a7eu, 0x41d9u, {0x8cu, 0x37u, 0x37u, 0xbdu, 0xe6u, 0x2au, 0x07u, 0xd6u}};
constexpr GUID kPackageProvider = {0xaf406016u, 0xe850u, 0x4aa8u, {0xa8u, 0x8du, 0x2fu, 0x3du, 0xcbu, 0x9du, 0xacu, 0x7eu}};
constexpr GUID kPackageInterface = {0x0b9d556eu, 0xab70u, 0x43f4u, {0xbau, 0xa0u, 0x99u, 0x99u, 0xacu, 0x4cu, 0xb0u, 0x40u}};
constexpr GUID kSaveProvider = {0x704c3f58u, 0xe629u, 0x4cc2u, {0xb1u, 0x97u, 0x30u, 0x51u, 0x1bu, 0x99u, 0x6fu, 0xe2u}};
constexpr GUID kSaveInterface2026 = {0x1bfff3afu, 0xf14au, 0x40a3u, {0x8eu, 0x35u, 0x9au, 0xdau, 0x90u, 0x65u, 0x93u, 0xf9u}};
constexpr GUID kNetworkProvider = {0x37e56907u, 0x2f10u, 0x41e8u, {0xb7u, 0x2fu, 0x36u, 0xedu, 0xb1u, 0x85u, 0x33u, 0x1au}};
constexpr GUID kNetworkInterface2026 = {0xbf2346b2u, 0x39afu, 0x4658u, {0xb5u, 0xeau, 0x44u, 0x71u, 0x3cu, 0x7eu, 0x83u, 0xb3u}};
constexpr GUID kHdrProvider = {0x03f0fe74u, 0xfdd9u, 0x4e5cu, {0xb6u, 0x30u, 0xf9u, 0x33u, 0x9cu, 0x47u, 0xacu, 0xc5u}};
constexpr GUID kHdrInterface = {0x35f07670u, 0x706eu, 0x4bfbu, {0x94u, 0x76u, 0x09u, 0x07u, 0x98u, 0xc5u, 0xebu, 0xf3u}};
constexpr GUID kShellProvider = {0x1b339674u, 0x328du, 0x4283u, {0xa2u, 0x00u, 0x31u, 0x71u, 0xf1u, 0x8du, 0x36u, 0x39u}};
constexpr GUID kGameUiProvider = {0xdfcd4649u, 0x4ff8u, 0x4043u, {0xbau, 0x07u, 0x35u, 0xd6u, 0x07u, 0xdfu, 0x98u, 0xb0u}};
constexpr GUID kGameUiInterface2026 = {0xeaf669dfu, 0x5542u, 0x4590u, {0x99u, 0xa3u, 0x8du, 0xc0u, 0x61u, 0xf8u, 0x37u, 0xccu}};
constexpr GUID kSpeechProvider = {0x3e241977u, 0x6237u, 0x41e9u, {0x85u, 0x59u, 0x10u, 0x2cu, 0x2du, 0x99u, 0x83u, 0xf1u}};
constexpr GUID kSpeechInterface = {0xd722b373u, 0x8c4du, 0x4692u, {0x9eu, 0x51u, 0xd6u, 0xadu, 0x9bu, 0x37u, 0xaau, 0x7du}};
constexpr GUID kIidUnknown = {0x00000000u, 0x0000u, 0x0000u, {0xc0u, 0, 0, 0, 0, 0, 0, 0x46u}};

constexpr const GUID* kTaskQueueIids[] = {&kTaskQueueProvider};
constexpr const GUID* kSystemIids[] = {&kSystemInterfaceA, &kSystemInterfaceB};
constexpr const GUID* kAnalyticsIids[] = {&kAnalyticsProvider};
constexpr const GUID* kUserIids[] = {&kUserInterface, &kUserProvider};
constexpr const GUID* kUserGamertagIids[] = {&kUserGamertagInterface};
constexpr const GUID* kUserDevicesIids[] = {&kUserDevicesInterface};
constexpr const GUID* kGameTitleIids[] = {&kGameTitleInterface};
constexpr const GUID* kGameFeaturesIids[] = {&kGameFeatures};
constexpr const GUID* kGameInvitesIids[] = {&kGameInvites};
constexpr const GUID* kGameEventsIids[] = {&kGameEvents};
constexpr const GUID* kStorageIids[] = {&kStorageInterface, &kStorageInterface2026};
constexpr const GUID* kPackageIids[] = {&kPackageInterface};
constexpr const GUID* kGameSaveIids[] = {&kSaveProvider, &kSaveInterface2026};
constexpr const GUID* kNetworkingIids[] = {&kNetworkProvider, &kNetworkInterface2026};
constexpr const GUID* kDisplayHdrIids[] = {&kHdrInterface};
constexpr const GUID* kDisplayShellIids[] = {&kShellProvider};
constexpr const GUID* kGameUiIids[] = {&kGameUiInterface2026};
constexpr const GUID* kSpeechIids[] = {&kSpeechInterface};

bool identify(const GUID& provider, const GUID& iid, std::uint32_t* area) noexcept {
    using detail::same;
    if (same(provider, kTaskQueueProvider) && same(iid, kTaskQueueProvider)) {
        *area = kAreaTaskQueue;
        return true;
    }
    if (same(provider, kSystemProvider) && (same(iid, kSystemInterfaceA) || same(iid, kSystemInterfaceB))) {
        *area = kAreaSystem;
        return true;
    }
    if (same(provider, kAnalyticsProvider) && same(iid, kAnalyticsProvider)) {
        *area = kAreaAnalytics;
        return true;
    }
    if (same(provider, kUserProvider) && (same(iid, kUserInterface) || same(iid, kUserProvider))) {
        *area = kAreaUser;
        return true;
    }
    if (same(provider, kUserProvider) && same(iid, kUserGamertagInterface)) {
        *area = kAreaUserGamertag;
        return true;
    }
    if (same(provider, kUserDevicesProvider) && same(iid, kUserDevicesInterface)) {
        *area = kAreaUserDevices;
        return true;
    }
    if (same(provider, kGameTitleProvider) && same(iid, kGameTitleInterface)) {
        *area = kAreaGameTitle;
        return true;
    }
    if (same(provider, kGameFeatures) && same(iid, kGameFeatures)) {
        *area = kAreaGameFeatures;
        return true;
    }
    if (same(provider, kGameInvites) && same(iid, kGameInvites)) {
        *area = kAreaGameInvites;
        return true;
    }
    if (same(provider, kGameEvents) && same(iid, kGameEvents)) {
        *area = kAreaGameEvents;
        return true;
    }
    if (same(provider, kStorageProvider) && (same(iid, kStorageInterface) || same(iid, kStorageInterface2026))) {
        *area = kAreaStorage;
        return true;
    }
    if (same(provider, kPackageProvider) && same(iid, kPackageInterface)) {
        *area = kAreaPackage;
        return true;
    }
    if (same(provider, kSaveProvider) && (same(iid, kSaveProvider) || same(iid, kSaveInterface2026))) {
        *area = kAreaGameSave;
        return true;
    }
    if (same(provider, kNetworkProvider) && (same(iid, kNetworkProvider) || same(iid, kNetworkInterface2026))) {
        *area = kAreaNetworking;
        return true;
    }
    if (same(provider, kHdrProvider) && same(iid, kHdrInterface)) {
        *area = kAreaDisplayHdr;
        return true;
    }
    if (same(provider, kShellProvider) && same(iid, kShellProvider)) {
        *area = kAreaDisplayShell;
        return true;
    }
    if (same(provider, kGameUiProvider) && same(iid, kGameUiInterface2026)) {
        *area = kAreaGameUi;
        return true;
    }
    if (same(provider, kSpeechProvider) && same(iid, kSpeechInterface)) {
        *area = kAreaSpeech;
        return true;
    }
    return false;
}

}  // namespace

ConsoleServices::Impl::Impl(GuestProcessServices* guest_process) : process{guest_process} {
    tasks = detail::create_task_state(guest_process);
    game_saves = detail::create_game_save_state();
    display = detail::create_display_state();
    objects[kAreaTaskQueue].functions = detail::task_queue_table();
    objects[kAreaSystem].functions = detail::system_table();
    objects[kAreaAnalytics].functions = detail::analytics_table();
    objects[kAreaUser].functions = detail::user_table();
    objects[kAreaUserGamertag].functions = detail::user_gamertag_table();
    objects[kAreaUserDevices].functions = detail::user_devices_table();
    objects[kAreaGameTitle].functions = detail::game_title_table();
    objects[kAreaGameFeatures].functions = detail::game_features_table();
    objects[kAreaGameInvites].functions = detail::game_invites_table();
    objects[kAreaGameEvents].functions = detail::game_events_table();
    objects[kAreaStorage].functions = detail::storage_table();
    objects[kAreaPackage].functions = detail::package_table();
    objects[kAreaGameSave].functions = detail::game_save_table();
    objects[kAreaNetworking].functions = detail::networking_table();
    objects[kAreaDisplayHdr].functions = detail::display_hdr_table();
    objects[kAreaDisplayShell].functions = detail::display_shell_table();
    objects[kAreaGameUi].functions = detail::game_ui_table();
    objects[kAreaSpeech].functions = detail::speech_table();
    for (std::uint32_t a = 0; a < kAreas; ++a) {
        objects[a].area = a;
        objects[a].refs.store(0u, std::memory_order_relaxed);
    }
}

// Ends the task-queue state first: it may still hold work for the area objects.
ConsoleServices::Impl::~Impl() {
    tasks.reset();
    game_saves.reset();
    display.reset();  // releases the display power requests still held
}

namespace detail {

ConsoleServices::Impl* active() noexcept {
    return g_active.load(std::memory_order_acquire);
}

void gap(ConsoleServices::Impl* im, const std::string& line) noexcept {
    if (im == nullptr) {
        return;
    }
    bool fresh = false;
    try {
        std::lock_guard lk{im->mu};
        ++im->stats.method_gap_calls;
        if (std::find(im->gaps.begin(), im->gaps.end(), line) == im->gaps.end()) {
            if (im->gaps.size() < kMaxGaps) {
                im->gaps.push_back(line);
            }
            fresh = true;
        }
    } catch (...) {
    }
    if (fresh) {
        try {
            core::CompatibilityDiagnostics::instance().record(core::DiagnosticCategory::UnresolvedImportSymbol,
                                                              core::ErrorCategory::UnsupportedFeature, kSubsystem,
                                                              "xgameruntime.dll area: " + line);
        } catch (...) {
        }
    }
}

void gap(const std::string& line) noexcept {
    gap(active(), line);
}

void note_missing(std::uint32_t area, std::size_t slot_index) noexcept {
    try {
        char buf[32]{};
        (void)std::snprintf(buf, sizeof(buf), "0x%zx", slot_index * 8u);
        std::string line{area < kAreas ? kAreaNames[area] : std::string_view{"unknown area"}};
        line += " method at table offset ";
        line += buf;
        line += " not implemented";
        gap(line);
    } catch (...) {
    }
}

ULONG WINAPI add_ref(void* self) noexcept {
    auto* const h = static_cast<ObjectHeader*>(self);
    return h->refs.fetch_add(1u, std::memory_order_acq_rel) + 1u;
}

// The object stays alive at zero: it belongs to the guest process (xgameruntime.rs: "the object is
// static"), a guest that keeps using a released object does not touch freed memory. A release
// without a matching reference stays at zero.
ULONG WINAPI release(void* self) noexcept {
    auto* const h = static_cast<ObjectHeader*>(self);
    std::uint32_t cur = h->refs.load(std::memory_order_acquire);
    while (cur != 0u) {
        if (h->refs.compare_exchange_weak(cur, cur - 1u, std::memory_order_acq_rel)) {
            return cur - 1u;
        }
    }
    return 0u;
}

HRESULT query_interface_impl(void* self, const GUID* iid, void** out, const GUID* const* known, std::size_t count) noexcept {
    if (out == nullptr) {
        return E_POINTER;
    }
    *out = nullptr;
    if (iid == nullptr) {
        return E_INVALIDARG;
    }
    bool ok = same(*iid, kIidUnknown);
    for (std::size_t i = 0; i < count && !ok; ++i) {
        ok = same(*iid, *known[i]);
    }
    if (!ok) {
        return E_NOINTERFACE;
    }
    (void)add_ref(self);
    *out = self;
    return S_OK;
}

HRESULT put_string(std::string_view text, std::size_t size, char* buffer, std::size_t* used) noexcept {
    const std::size_t len = text.size() + 1u;
    if (buffer == nullptr || size < len) {
        return kENotSufficientBuffer;
    }
    std::memcpy(buffer, text.data(), text.size());
    buffer[text.size()] = '\0';
    if (used != nullptr) {
        *used = len;
    }
    return S_OK;
}

std::string title_id_text(std::uint32_t title_id) {
    char buf[16]{};
    (void)std::snprintf(buf, sizeof(buf), "%08X", static_cast<unsigned>(title_id));
    return std::string{buf};
}

// Table helpers for the area files: the interface identifiers an area answers in QueryInterface.
const GUID* const* task_queue_iids(std::size_t* n) noexcept {
    *n = std::size(kTaskQueueIids);
    return kTaskQueueIids;
}
const GUID* const* system_iids(std::size_t* n) noexcept {
    *n = std::size(kSystemIids);
    return kSystemIids;
}
const GUID* const* analytics_iids(std::size_t* n) noexcept {
    *n = std::size(kAnalyticsIids);
    return kAnalyticsIids;
}
const GUID* const* user_iids(std::size_t* n) noexcept {
    *n = std::size(kUserIids);
    return kUserIids;
}
const GUID* const* user_gamertag_iids(std::size_t* n) noexcept {
    *n = std::size(kUserGamertagIids);
    return kUserGamertagIids;
}
const GUID* const* user_devices_iids(std::size_t* n) noexcept {
    *n = std::size(kUserDevicesIids);
    return kUserDevicesIids;
}
const GUID* const* game_title_iids(std::size_t* n) noexcept {
    *n = std::size(kGameTitleIids);
    return kGameTitleIids;
}
const GUID* const* game_features_iids(std::size_t* n) noexcept {
    *n = std::size(kGameFeaturesIids);
    return kGameFeaturesIids;
}
const GUID* const* game_invites_iids(std::size_t* n) noexcept {
    *n = std::size(kGameInvitesIids);
    return kGameInvitesIids;
}
const GUID* const* game_events_iids(std::size_t* n) noexcept {
    *n = std::size(kGameEventsIids);
    return kGameEventsIids;
}
const GUID* const* storage_iids(std::size_t* n) noexcept {
    *n = std::size(kStorageIids);
    return kStorageIids;
}
const GUID* const* package_iids(std::size_t* n) noexcept {
    *n = std::size(kPackageIids);
    return kPackageIids;
}
const GUID* const* game_save_iids(std::size_t* n) noexcept {
    *n = std::size(kGameSaveIids);
    return kGameSaveIids;
}
const GUID* const* networking_iids(std::size_t* n) noexcept {
    *n = std::size(kNetworkingIids);
    return kNetworkingIids;
}
const GUID* const* display_hdr_iids(std::size_t* n) noexcept {
    *n = std::size(kDisplayHdrIids);
    return kDisplayHdrIids;
}
const GUID* const* display_shell_iids(std::size_t* n) noexcept {
    *n = std::size(kDisplayShellIids);
    return kDisplayShellIids;
}
const GUID* const* game_ui_iids(std::size_t* n) noexcept {
    *n = std::size(kGameUiIids);
    return kGameUiIids;
}
const GUID* const* speech_iids(std::size_t* n) noexcept {
    *n = std::size(kSpeechIids);
    return kSpeechIids;
}

}  // namespace detail

ConsoleServices::ConsoleServices(exec::HostImportRegistry* registry, GuestProcessServices* process)
    : impl_{std::make_unique<Impl>(process)} {
    impl_->registry = registry;
}

void ConsoleServices::set_game_ui_host(GameUiHost* host) noexcept {
    detail::game_ui_set_host(host);
}

}  // namespace pz::abi::console_services

namespace pz::abi {

void set_console_game_ui_host(GameUiHost* host) noexcept {
    console_services::ConsoleServices::set_game_ui_host(host);
}

}  // namespace pz::abi

namespace pz::abi::console_services {

ConsoleServices::~ConsoleServices() {
    detail::game_ui_shutdown();  // dialogs still open are withdrawn before their async calls go
    // The provider threads of the task-queue area end first (they only touch that state).
    impl_->tasks.reset();
    Impl* expected = impl_.get();
    (void)g_active.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
}

bool ConsoleServices::activate() noexcept {
    Impl* expected = nullptr;
    return g_active.compare_exchange_strong(expected, impl_.get(), std::memory_order_acq_rel);
}

void ConsoleServices::set_console_profile(ConsoleProfile profile) noexcept {
    std::lock_guard lk{impl_->mu};
    impl_->profile = profile;
}

void ConsoleServices::set_title_id(std::uint32_t title_id) noexcept {
    std::lock_guard lk{impl_->mu};
    impl_->title_id = title_id;
}

void ConsoleServices::set_title_storage(TitleStorage storage) {
    std::lock_guard lk{impl_->mu};
    impl_->storage = std::move(storage);
}

bool ConsoleServices::query(const GUID& provider, const GUID& interface_id, void** out) noexcept {
    std::uint32_t area = 0;
    if (out == nullptr || !identify(provider, interface_id, &area)) {
        return false;
    }
    ObjectHeader& object = impl_->objects[area];
    (void)detail::add_ref(&object);  // the caller's reference
    *out = &object;
    std::lock_guard lk{impl_->mu};
    ++impl_->stats.areas_served;
    return true;
}

ServiceStats ConsoleServices::stats() const {
    std::lock_guard lk{impl_->mu};
    return impl_->stats;
}

std::vector<std::string> ConsoleServices::gaps() const {
    std::lock_guard lk{impl_->mu};
    return impl_->gaps;
}

}  // namespace pz::abi::console_services
