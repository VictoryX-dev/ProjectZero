// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-064: the input interface of gameinput.dll - GameInputCreate, the interface object, the gamepad
// devices and the readings. Adapted to C++ from ReVIctory (GPL-3.0-or-later, commit 22c60db,
// crates/victory-hle/src/modules/gameinput.rs: the object tables and the semantics of each method that
// is served here; not its poll thread, keyboard stand-in pad, HID pads or rumble).
//
// How a title reaches the interface: it imports gameinput.dll by ordinal 1 (GameInputCreate(out)) and
// gets one object whose first field is a table of method addresses. Method slots, by table offset:
//   input interface  0x08 AddRef, 0x10 Release, 0x18 current timestamp, 0x20 current reading
//   reading          0x08 AddRef, 0x10 Release, 0x18 input kind, 0x20 sequence number, 0x28 timestamp,
//                    0x30 device, 0x70 key count, 0x78 key state, 0xb0 gamepad state
//   device           0x08 / 0x10 (devices live as long as the guest process), 0x18 information, 0x20 status,
//                    0x50 set rumble (low and high frequency motors; the trigger motors are not driven and a
//                    request for them is recorded once)
// Every other slot - QueryInterface, next / previous / temporal readings, device and reading
// callbacks, dispatcher, device lookup, raw access, readings of other kinds (the mouse among them:
// ReVIctory does not serve it either) - answers
// "not implemented" (E_NOTIMPL, or 0 / false where the slot returns a count or a flag) and is recorded
// once (gaps()). A title that only polls the current reading needs none of them.
//
// Readings: the four host pad slots are four devices, and the host keyboard is a fifth (kind 0x10): its
// reading is the list of keys held (virtual key, scan code; no character, as ReVIctory), in virtual-key order,
// empty while no window of this process is in front or while the overlay holds the input; a new reading is made
// when the list changes. The keyboard is there whenever the source has one (poll_keyboard), connected with an
// empty list at rest, so a call for the keyboard kind answers a reading, never "not found", on such a source.
// The pad slots: A current-reading call polls the source and, when
// the state of a slot differs from the one its latest reading has (or that slot just connected), makes a
// new reading with the next sequence number of that device; an unchanged pad answers with the same
// reading again. Without a device the newest reading of any connected device is answered. A slot with no
// controller has no reading: the call answers READING_NOT_FOUND (every slot empty or the kind not
// offered) or DEVICE_DISCONNECTED (that device asked for), never a neutral pad. There is no history:
// only the latest reading of each device exists besides those the title still holds.
//
// Everything lives in one ConsoleInput per guest process and ends with it.

#include "console_input.hpp"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <iterator>
#include <mutex>
#include <new>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace pz::abi::console_input {

namespace {

using Hr = std::int32_t;

constexpr Hr kOk = 0;
constexpr Hr kNotImpl = static_cast<Hr>(0x80004001u);
constexpr Hr kNoInterface = static_cast<Hr>(0x80004002u);
constexpr Hr kUnexpected = static_cast<Hr>(0x8000FFFFu);
constexpr Hr kOutOfMemory = static_cast<Hr>(0x8007000Eu);
constexpr Hr kInvalidArg = static_cast<Hr>(0x80070057u);
// The documented errors of the input API (gameinput.rs).
constexpr Hr kDeviceDisconnected = static_cast<Hr>(0x838A0001u);
constexpr Hr kReadingNotFound = static_cast<Hr>(0x838A0003u);

constexpr std::uint32_t kGamepadKind = 0x40000u;
constexpr std::uint32_t kKeyboardKind = 0x10u;
constexpr std::uint32_t kKeyboardDevice = kConsoleGamepadSlots;  // device index of the keyboard
constexpr std::uint32_t kDeviceCount = kConsoleGamepadSlots + 1u;
constexpr std::uint32_t kStatusConnected = 0x3u;  // connected, input enabled
constexpr std::size_t kMaxGaps = 64u;
constexpr std::size_t kInputSlots = 22u;    // method slots of the interface and the device
constexpr std::size_t kReadingSlots = 25u;  // method slots of a reading

enum class Kind : std::uint8_t { Input, Device, Reading };

std::atomic<ConsoleInput::Impl*> g_active{nullptr};

struct ObjectHeader {
    const void* const* vtable;
    ConsoleInput::Impl* impl;
};

// What a device says about itself (public layout, zero where there is nothing to say). The title reads
// the id at +0x20.
struct DeviceInfo {
    std::uint32_t size;
    std::uint16_t vendor;
    std::uint16_t product;
    std::uint16_t revision;
    std::uint8_t interface_number;
    std::uint8_t collection;
    std::uint16_t usage[2];
    std::uint16_t versions[8];
    std::uint8_t id[32];
    std::uint8_t root_id[32];
    std::int32_t family;
    std::uint32_t capabilities;
    std::uint32_t supported_input;
    std::uint32_t rumble_motors;
    std::uint64_t rest[26];  // counts and optional detail pointers
};
static_assert(offsetof(DeviceInfo, id) == 0x20u);
static_assert(sizeof(DeviceInfo) == 0x140u);

struct DeviceObject {
    ObjectHeader head;
    std::uint32_t index;
    DeviceInfo info;
};

// One key held, as the title reads it (public layout of GameInputKeyState, 12 bytes).
struct KeyRecord {
    std::uint32_t scan_code;
    std::uint32_t code_point;
    std::uint8_t virtual_key;
    std::uint8_t dead_key;
};
static_assert(sizeof(KeyRecord) == 12u);

struct ReadingObject {
    ObjectHeader head;
    std::uint32_t refs;  // references the title holds
    bool latest;         // the newest reading of its device: the provider keeps it
    std::uint32_t device;
    std::uint64_t order;     // creation order over all devices (which reading is the newest)
    std::uint64_t sequence;  // per device, from 1
    std::uint64_t timestamp;  // microseconds since the guest process's input started
    std::uint32_t kind;       // kGamepadKind or kKeyboardKind
    ConsoleGamepadState state;
    std::vector<KeyRecord> keys;
};

const void* const* input_table() noexcept;
const void* const* device_table() noexcept;
const void* const* reading_table() noexcept;

}  // namespace

struct ConsoleInput::Impl {
    struct Slot {
        bool connected{false};
        HostGamepadState last{};
        std::vector<std::uint8_t> last_keys;
        ReadingObject* latest{nullptr};
        std::uint64_t sequence{0};
    };

    mutable std::mutex mu;
    ConsoleInputSource* source{nullptr};
    std::unique_ptr<ConsoleInputSource> owned_source;
    std::chrono::steady_clock::time_point start{std::chrono::steady_clock::now()};
    ObjectHeader object{};
    std::uint32_t object_refs{0};
    std::array<DeviceObject, kDeviceCount> devices{};
    std::array<Slot, kDeviceCount> slots{};
    std::array<bool, kConsoleGamepadSlots> rumbling{};  // a pad the title set to vibrate (stopped at the end)
    std::vector<std::unique_ptr<ReadingObject>> readings;
    std::uint64_t order{0};
    InputStats stats{};
    std::vector<std::string> gaps;
};

namespace {

using Impl = ConsoleInput::Impl;

Impl& impl_of(const void* self) noexcept {
    return *static_cast<const ObjectHeader*>(self)->impl;
}

template <typename F>
const void* fn(F f) noexcept {
    return reinterpret_cast<const void*>(f);
}

std::uint64_t now_us(const Impl& im) noexcept {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - im.start).count());
}

void record_gap(Impl& im, Kind kind, unsigned offset) noexcept {
    try {
        char text[96]{};
        const char* const what = kind == Kind::Input ? "input" : kind == Kind::Device ? "input device" : "input reading";
        (void)std::snprintf(text, sizeof(text), "%s method at table offset 0x%x not implemented", what, offset);
        std::lock_guard lk{im.mu};
        ++im.stats.method_gap_calls;
        if (im.gaps.size() < kMaxGaps && std::find(im.gaps.begin(), im.gaps.end(), text) == im.gaps.end()) {
            im.gaps.emplace_back(text);
        }
    } catch (...) {
    }
}

// A reading goes when the title holds no reference and it is no longer its device's latest.
void free_if_unused(Impl& im, ReadingObject* r) noexcept {
    if (r->refs != 0u || r->latest) {
        return;
    }
    const auto it = std::find_if(im.readings.begin(), im.readings.end(), [r](const auto& p) { return p.get() == r; });
    if (it != im.readings.end()) {
        im.readings.erase(it);
    }
}

void drop_latest(Impl& im, Impl::Slot& slot) noexcept {
    if (slot.latest != nullptr) {
        ReadingObject* const r = slot.latest;
        slot.latest = nullptr;
        r->latest = false;
        free_if_unused(im, r);
    }
}

// Asks the source about slot `i` and brings the slot's reading up to date. Caller holds the lock.
// False: out of memory (the slot is left as it was).
bool poll_keyboard_slot(Impl& im, Impl::Slot& slot) noexcept {
    std::vector<std::uint8_t> held;
    bool have = false;
    try {
        have = im.source->poll_keyboard(held);
    } catch (...) {
        have = false;
    }
    if (!have) {
        slot.connected = false;
        drop_latest(im, slot);
        slot.last_keys.clear();
        return true;
    }
    try {
        std::sort(held.begin(), held.end());
        held.erase(std::unique(held.begin(), held.end()), held.end());
        if (slot.connected && slot.latest != nullptr && held == slot.last_keys) {
            return true;
        }
        auto made = std::make_unique<ReadingObject>();
        ReadingObject* const r = made.get();
        r->head = ObjectHeader{reading_table(), &im};
        r->refs = 0u;
        r->latest = true;
        r->device = kKeyboardDevice;
        r->order = ++im.order;
        r->sequence = slot.sequence + 1u;
        r->timestamp = now_us(im);
        r->kind = kKeyboardKind;
        r->keys.reserve(held.size());
        for (const std::uint8_t vk : held) {
            // No character: the title reads scan codes and virtual keys (ReVIctory does the same).
            r->keys.push_back(KeyRecord{MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX), 0u, vk, 0u});
        }
        im.readings.push_back(std::move(made));
        drop_latest(im, slot);
        slot.latest = r;
        slot.sequence = r->sequence;
        slot.last_keys = std::move(held);
        slot.connected = true;
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    }
}

bool poll_slot(Impl& im, std::uint32_t i) noexcept {
    Impl::Slot& slot = im.slots[i];
    if (i == kKeyboardDevice) {
        return poll_keyboard_slot(im, slot);
    }
    HostGamepadState host{};
    if (!im.source->poll_gamepad(i, host)) {
        slot.connected = false;
        drop_latest(im, slot);
        return true;
    }
    if (slot.connected && slot.latest != nullptr && host == slot.last) {
        return true;
    }
    try {
        auto made = std::make_unique<ReadingObject>();
        ReadingObject* const r = made.get();
        r->head = ObjectHeader{reading_table(), &im};
        r->refs = 0u;
        r->latest = true;
        r->device = i;
        r->order = ++im.order;
        r->sequence = slot.sequence + 1u;
        r->timestamp = now_us(im);
        r->kind = kGamepadKind;
        r->state = map_host_gamepad(host);
        im.readings.push_back(std::move(made));
        drop_latest(im, slot);
        slot.latest = r;
        slot.sequence = r->sequence;
        slot.last = host;
        slot.connected = true;
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    }
}

// ---- gaps ---------------------------------------------------------------------------------------------

template <Kind K, unsigned Slot, typename Ret>
Ret WINAPI gap_method(void* self) noexcept {
    record_gap(impl_of(self), K, Slot);
    if constexpr (std::is_same_v<Ret, Hr>) {
        return kNotImpl;
    } else {
        return Ret{};
    }
}

template <Kind K, typename Ret, std::size_t... I>
std::array<const void*, sizeof...(I)> build_gaps(std::index_sequence<I...>) noexcept {
    return {{fn(&gap_method<K, static_cast<unsigned>(I * 8u), Ret>)...}};
}

// Slot 0 of every object: QueryInterface. No other interface is offered.
template <Kind K>
Hr WINAPI query_interface(void* self, const void* /*iid*/, void** out) noexcept {
    record_gap(impl_of(self), K, 0u);
    if (out != nullptr) {
        *out = nullptr;
    }
    return kNoInterface;
}

// ---- the input interface ------------------------------------------------------------------------------

// Reference counting of the interface: GameInputCreate hands out one reference per call. The object
// lives as long as the guest process, so the last Release frees nothing.
std::uint32_t WINAPI input_add_ref(void* self) noexcept {
    Impl& im = impl_of(self);
    std::lock_guard lk{im.mu};
    return ++im.object_refs;
}

std::uint32_t WINAPI input_release(void* self) noexcept {
    Impl& im = impl_of(self);
    std::lock_guard lk{im.mu};
    if (im.object_refs != 0u) {
        --im.object_refs;
    }
    return im.object_refs;
}

std::uint64_t WINAPI input_timestamp(void* self) noexcept {
    return now_us(impl_of(self));
}

// GetCurrentReading(kind, device, out): see the file comment.
Hr WINAPI input_current_reading(void* self, std::uint32_t kind, void* device, void** out) noexcept {
    if (out == nullptr) {
        return kInvalidArg;
    }
    *out = nullptr;
    Impl& im = impl_of(self);
    std::lock_guard lk{im.mu};
    ReadingObject* found = nullptr;
    Hr hr = kReadingNotFound;
    if (device == nullptr) {
        for (std::uint32_t i = 0; i < kDeviceCount; ++i) {
            if (!poll_slot(im, i)) {
                return kOutOfMemory;
            }
        }
        for (const Impl::Slot& s : im.slots) {
            if (s.connected && s.latest != nullptr && (s.latest->kind & kind) != 0u &&
                (found == nullptr || s.latest->order > found->order)) {
                found = s.latest;
            }
        }
    } else {
        std::uint32_t index = kDeviceCount;
        for (std::uint32_t i = 0; i < kDeviceCount; ++i) {
            if (device == static_cast<void*>(&im.devices[i])) {
                index = i;
            }
        }
        if (index == kDeviceCount) {
            return kInvalidArg;  // not one of this interface's devices
        }
        if (!poll_slot(im, index)) {
            return kOutOfMemory;
        }
        if (!im.slots[index].connected) {
            hr = kDeviceDisconnected;
        } else if (im.slots[index].latest != nullptr && (im.slots[index].latest->kind & kind) != 0u) {
            found = im.slots[index].latest;
        }
    }
    if (found == nullptr) {
        ++im.stats.no_reading_results;
        return hr;
    }
    ++found->refs;
    ++im.stats.readings_handed;
    *out = found;
    return kOk;
}

const void* const* input_table() noexcept {
    static const auto table = [] {
        auto t = build_gaps<Kind::Input, Hr>(std::make_index_sequence<kInputSlots>{});
        t[0x00 / 8] = fn(&query_interface<Kind::Input>);
        t[0x08 / 8] = fn(&input_add_ref);
        t[0x10 / 8] = fn(&input_release);
        t[0x18 / 8] = fn(&input_timestamp);
        t[0x20 / 8] = fn(&input_current_reading);
        // Unregister callback returns a flag: "not stopped" is false, never E_NOTIMPL's low byte.
        t[0x68 / 8] = fn(&gap_method<Kind::Input, 0x68u, bool>);
        return t;
    }();
    return table.data();
}

// ---- devices ------------------------------------------------------------------------------------------

std::uint32_t WINAPI device_add_ref(void* /*self*/) noexcept {
    return 1u;  // devices live as long as the guest process
}

const DeviceInfo* WINAPI device_info(void* self) noexcept {
    return &static_cast<DeviceObject*>(self)->info;
}

std::uint32_t WINAPI device_status(void* self) noexcept {
    const DeviceObject* const d = static_cast<DeviceObject*>(self);
    Impl& im = *d->head.impl;
    std::lock_guard lk{im.mu};
    if (!poll_slot(im, d->index)) {
        return 0u;
    }
    return im.slots[d->index].connected ? kStatusConnected : 0u;
}

// SetRumbleState(const float params[4]): low frequency, high frequency, left trigger, right trigger, each 0..1
// (public GameInputRumbleParams). The two body motors go to the source; the trigger motors are not driven (no
// host API without a redistributable, as in ReVIctory) and a request for them is recorded once. The keyboard has
// no motors.
void record_note(Impl& im, const char* text) noexcept {
    try {
        std::lock_guard lk{im.mu};
        if (im.gaps.size() < kMaxGaps && std::find(im.gaps.begin(), im.gaps.end(), text) == im.gaps.end()) {
            im.gaps.emplace_back(text);
        }
    } catch (...) {
    }
}

void WINAPI device_set_rumble(void* self, const float* params) noexcept {
    const DeviceObject* const d = static_cast<DeviceObject*>(self);
    Impl& im = *d->head.impl;
    if (d->index >= kConsoleGamepadSlots) {
        return;
    }
    const auto level = [](float v) noexcept {
        if (!(v > 0.0f)) {
            return 0.0f;  // also NaN
        }
        return v > 1.0f ? 1.0f : v;
    };
    const float low = params != nullptr ? level(params[0]) : 0.0f;
    const float high = params != nullptr ? level(params[1]) : 0.0f;
    if (params != nullptr && (level(params[2]) > 0.0f || level(params[3]) > 0.0f)) {
        record_note(im, "input device rumble of the trigger motors not driven");
    }
    const auto speed = [](float v) { return static_cast<std::uint16_t>(v * 65535.0f); };
    const std::uint16_t lo = speed(low);
    const std::uint16_t hi = speed(high);
    {
        std::lock_guard lk{im.mu};
        im.rumbling[d->index] = lo != 0u || hi != 0u;
    }
    im.source->set_rumble(d->index, lo, hi);
}

const void* const* device_table() noexcept {
    static const auto table = [] {
        auto t = build_gaps<Kind::Device, Hr>(std::make_index_sequence<kInputSlots>{});
        t[0x00 / 8] = fn(&query_interface<Kind::Device>);
        t[0x08 / 8] = fn(&device_add_ref);
        t[0x10 / 8] = fn(&device_add_ref);
        t[0x18 / 8] = fn(&device_info);
        t[0x20 / 8] = fn(&device_status);
        t[0x50 / 8] = fn(&device_set_rumble);
        return t;
    }();
    return table.data();
}

// ---- readings -----------------------------------------------------------------------------------------

std::uint32_t WINAPI reading_add_ref(void* self) noexcept {
    ReadingObject* const r = static_cast<ReadingObject*>(self);
    Impl& im = *r->head.impl;
    std::lock_guard lk{im.mu};
    return ++r->refs;
}

std::uint32_t WINAPI reading_release(void* self) noexcept {
    ReadingObject* const r = static_cast<ReadingObject*>(self);
    Impl& im = *r->head.impl;
    std::lock_guard lk{im.mu};
    if (r->refs == 0u) {
        return 0u;
    }
    const std::uint32_t left = --r->refs;
    free_if_unused(im, r);  // r may be gone: only `left` is used after this
    return left;
}

std::uint32_t WINAPI reading_input_kind(void* self) noexcept {
    return static_cast<ReadingObject*>(self)->kind;
}

std::uint64_t WINAPI reading_sequence_number(void* self, std::uint32_t kind) noexcept {
    const ReadingObject* const r = static_cast<ReadingObject*>(self);
    return (kind & r->kind) != 0u ? r->sequence : 0u;
}

std::uint64_t WINAPI reading_timestamp(void* self) noexcept {
    return static_cast<ReadingObject*>(self)->timestamp;
}

// The device needs no reference of the title.
void WINAPI reading_device(void* self, void** out) noexcept {
    ReadingObject* const r = static_cast<ReadingObject*>(self);
    if (out != nullptr) {
        *out = &r->head.impl->devices[r->device];
    }
}

bool WINAPI reading_gamepad_state(void* self, ConsoleGamepadState* out) noexcept {
    const ReadingObject* const r = static_cast<ReadingObject*>(self);
    if (out == nullptr || r->kind != kGamepadKind) {
        return false;  // a keyboard reading has no gamepad state
    }
    *out = r->state;
    return true;
}

// 0x70: the number of keys held (0 for a reading of another kind). 0x78: copies up to `count` of them.
std::uint32_t WINAPI reading_key_count(void* self) noexcept {
    return static_cast<std::uint32_t>(static_cast<ReadingObject*>(self)->keys.size());
}

std::uint32_t WINAPI reading_key_state(void* self, std::uint32_t count, KeyRecord* out) noexcept {
    const ReadingObject* const r = static_cast<ReadingObject*>(self);
    if (out == nullptr) {
        return 0u;
    }
    const std::uint32_t n = std::min<std::uint32_t>(count, static_cast<std::uint32_t>(r->keys.size()));
    for (std::uint32_t i = 0; i < n; ++i) {
        out[i] = r->keys[i];
    }
    return n;
}

const void* const* reading_table() noexcept {
    static const auto table = [] {
        // The slots of other kinds return a count or a flag: 0 says "no data of that kind".
        auto t = build_gaps<Kind::Reading, std::uint64_t>(std::make_index_sequence<kReadingSlots>{});
        t[0x00 / 8] = fn(&query_interface<Kind::Reading>);
        t[0x08 / 8] = fn(&reading_add_ref);
        t[0x10 / 8] = fn(&reading_release);
        t[0x18 / 8] = fn(&reading_input_kind);
        t[0x20 / 8] = fn(&reading_sequence_number);
        t[0x28 / 8] = fn(&reading_timestamp);
        t[0x30 / 8] = fn(&reading_device);
        t[0x70 / 8] = fn(&reading_key_count);
        t[0x78 / 8] = fn(&reading_key_state);
        t[0xb0 / 8] = fn(&reading_gamepad_state);
        return t;
    }();
    return table.data();
}

// gameinput.dll!GameInputCreate(IGameInput** out): one reference to the interface per call.
Hr WINAPI game_input_create(void** out) noexcept {
    if (out == nullptr) {
        return kInvalidArg;
    }
    *out = nullptr;
    Impl* const im = g_active.load(std::memory_order_acquire);
    if (im == nullptr) {
        return kUnexpected;
    }
    std::lock_guard lk{im->mu};
    ++im->object_refs;
    ++im->stats.interface_requests;
    *out = &im->object;
    return kOk;
}

}  // namespace

ConsoleInput::ConsoleInput(ConsoleInputSource* source) : impl_{std::make_unique<Impl>()} {
    Impl& im = *impl_;
    if (source == nullptr) {
        im.owned_source = ConsoleInputSource::create_host_default();
        source = im.owned_source.get();
    }
    im.source = source;
    im.object = ObjectHeader{input_table(), &im};
    for (std::uint32_t i = 0; i < kDeviceCount; ++i) {
        DeviceObject& d = im.devices[i];
        d.head = ObjectHeader{device_table(), &im};
        d.index = i;
        d.info = DeviceInfo{};
        d.info.size = sizeof(DeviceInfo);
        d.info.supported_input = i == kKeyboardDevice ? kKeyboardKind : kGamepadKind;
        d.info.rumble_motors = i == kKeyboardDevice ? 0u : 0x3u;  // low and high frequency
        // "projectzero" and the slot: an identifier of this runtime's own, never a host device's.
        constexpr char kName[] = "projectzero";
        std::copy(kName, kName + sizeof(kName) - 1u, d.info.id);
        d.info.id[31] = static_cast<std::uint8_t>(i + 1u);
        std::copy(std::begin(d.info.id), std::end(d.info.id), d.info.root_id);
    }
}

ConsoleInput::~ConsoleInput() {
    // Whatever the title set to vibrate stops with it.
    for (std::uint32_t i = 0; i < kConsoleGamepadSlots; ++i) {
        if (impl_->rumbling[i] && impl_->source != nullptr) {
            impl_->source->set_rumble(i, 0u, 0u);
        }
    }
    Impl* expected = impl_.get();
    (void)g_active.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
}

bool ConsoleInput::activate() noexcept {
    Impl* expected = nullptr;
    return g_active.compare_exchange_strong(expected, impl_.get(), std::memory_order_acq_rel);
}

InputStats ConsoleInput::stats() const {
    std::lock_guard lk{impl_->mu};
    InputStats s = impl_->stats;
    for (const auto& r : impl_->readings) {
        s.readings_open += r->refs;
    }
    return s;
}

std::vector<std::string> ConsoleInput::gaps() const {
    std::lock_guard lk{impl_->mu};
    return impl_->gaps;
}

std::uintptr_t console_input_create_address() noexcept {
    return reinterpret_cast<std::uintptr_t>(&game_input_create);
}

}  // namespace pz::abi::console_input
