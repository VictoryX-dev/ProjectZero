// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-063: console runtime provider - the entry points of xgameruntime.dll and d3d12_xs.dll.
//
// How a console title reaches the game runtime (as ReVIctory documents it, GPL-3.0-or-later,
// crates/victory-hle/src/modules/xgameruntime.rs): the title rarely imports xgameruntime.dll. A stub
// linked into the title loads the DLL by name, looks up the *ApiImpl entry points and XErrorReport
// with GetProcAddress and initialises. Each runtime call then asks QueryApiImpl for an object of its
// area, named by a (provider, interface) identifier pair, calls one method on it and releases it. A
// query for an area that is not implemented fails, and the call returns that error to the title
// without touching the object.
//
// State of this file: the entry points exist and the initialisation sequence succeeds; the areas
// console_services.hpp lists are served, every other QueryApiImpl answers "not supported" and is
// recorded. Console
// device creation hands out the console device of console_device.hpp (over a host D3D12 device);
// its unimplemented methods are recorded. Nothing here pretends to work.

#include "pz/abi/console_runtime.hpp"

#include "console_device.hpp"
#include "console_input.hpp"
#include "console_memory.hpp"
#include "console_memory_gate.hpp"
#include "console_services.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <utility>

#include "pz/core/compatibility_diagnostics.hpp"
#include "pz/exec/host_imports.hpp"

namespace pz::abi {

struct ConsoleRuntimeProvider::State {
    mutable std::mutex mu;
    ConsoleRuntimeConfig config{};
    bool attached{false};
    ConsoleRuntimeCounters counters{};
    std::vector<ConsoleApiQuery> unimplemented{};
    std::vector<std::string> error_reports{};
    // The guest process's console graphics objects (attach() to on_guest_process_exit()); set and
    // reset on the embedder thread only, while no guest thread runs.
    std::unique_ptr<console_gpu::ConsoleGraphics> graphics{};
    // The gate between the core's guest-memory observation and the coherency of title textures: registered as
    // the process's observer in attach() when the process supports it; unregistered, then destroyed after
    // `graphics` (whose coherency component uses it), in on_guest_process_exit().
    std::unique_ptr<console_gpu::ConsoleMemoryGate> memory_gate{};
    GuestProcessServices* gate_process{nullptr};
    console_gpu::MemoryGateStats gate_stats{};  // the gate's, kept readable after the guest process ended
    // What the graphics objects recorded, kept readable after the guest process ended.
    console_gpu::GraphicsStats graphics_stats{};
    std::vector<std::string> graphics_gaps{};
    std::vector<std::string> shader_paths{};
    std::string device_refusal{};
    ConsolePresentation presentation{};
    // The guest process's game-runtime service areas; same lifetime rule as `graphics`.
    std::unique_ptr<console_services::ConsoleServices> services{};
    console_services::ServiceStats services_stats{};
    std::vector<std::string> service_gaps{};
    // The guest process's input objects (gameinput.dll); same lifetime rule as `graphics`.
    std::unique_ptr<console_input::ConsoleInput> input{};
    console_input::InputStats input_stats{};
    std::vector<std::string> input_gaps{};
    // The guest process's console memory module (xmem.dll); same lifetime rule as `graphics`.
    std::unique_ptr<console_memory::ConsoleMemory> memory{};
    console_memory::MemoryStats memory_stats{};
    std::vector<std::string> memory_gaps{};
};

namespace {

using State = ConsoleRuntimeProvider::State;

constexpr std::string_view kSubsystem = "pz.abi.console";
// HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED): what the runtime answers for an area it does not have.
constexpr HRESULT kNotSupported = static_cast<HRESULT>(0x80070032u);

// The attached provider's state. Guest imports are context-free function pointers.
std::atomic<State*> g_active{nullptr};

// ID3D12Device's interface identifier (public, d3d12.h). Titles import it from d3d12_xs.dll as data.
const GUID kIidD3D12Device = {0x189819f1u, 0x1db6u, 0x4b57u, {0xbeu, 0x54u, 0x18u, 0x21u, 0x33u, 0x9bu, 0x85u, 0xf7u}};

std::array<std::uint8_t, 16> guid_bytes(const GUID& g) noexcept {
    std::array<std::uint8_t, 16> out{};
    std::memcpy(out.data(), &g, out.size());
    return out;
}

void bump(std::uint64_t ConsoleRuntimeCounters::* field) noexcept {
    if (State* const st = g_active.load(std::memory_order_acquire); st != nullptr) {
        std::lock_guard lk{st->mu};
        ++(st->counters.*field);
    }
}

void diagnose(core::DiagnosticCategory category, const std::string& detail) noexcept {
    core::CompatibilityDiagnostics::instance().record(category, core::ErrorCategory::UnsupportedFeature, kSubsystem, detail);
}

// ---- xgameruntime.dll ------------------------------------------------------------------------------

HRESULT WINAPI c_XGameRuntimeInitialize() noexcept {
    bump(&ConsoleRuntimeCounters::runtime_initialize_calls);
    return S_OK;
}

void WINAPI c_XGameRuntimeUninitialize() noexcept {
    bump(&ConsoleRuntimeCounters::runtime_uninitialize_calls);
}

// The arguments identify the title's build of the runtime stub; they are not checked.
HRESULT WINAPI c_InitializeApiImpl(std::uint64_t /*version*/, std::uint64_t /*build*/) noexcept {
    bump(&ConsoleRuntimeCounters::api_initialize_calls);
    return S_OK;
}

HRESULT WINAPI c_InitializeApiImplEx(std::uint64_t /*version*/, std::uint64_t /*build*/, std::uint64_t /*flags*/) noexcept {
    bump(&ConsoleRuntimeCounters::api_initialize_calls);
    return S_OK;
}

// The stub prefers this entry when the module has it: the same three values and a pointer to the
// title's initialisation options (null unless the title initialises with options).
HRESULT WINAPI c_InitializeApiImplEx2(std::uint64_t /*version*/, std::uint64_t /*build*/, std::uint64_t /*flags*/,
                                      const void* /*options*/) noexcept {
    bump(&ConsoleRuntimeCounters::api_initialize_calls);
    return S_OK;
}

void WINAPI c_UninitializeApiImpl() noexcept {
    bump(&ConsoleRuntimeCounters::api_uninitialize_calls);
}

// An area the service layer (console_services.hpp) implements is handed out. Every other query
// fails with "not supported" and `out` is left untouched; each distinct (provider, interface) pair
// of those is recorded once.
HRESULT WINAPI c_QueryApiImpl(const GUID* provider, const GUID* iid, void** out) noexcept {
    State* const st = g_active.load(std::memory_order_acquire);
    if (st == nullptr) {
        return kNotSupported;
    }
    if (provider != nullptr && iid != nullptr && out != nullptr) {
        console_services::ConsoleServices* services = nullptr;
        {
            std::lock_guard lk{st->mu};
            services = st->services.get();  // stable while guest threads run (see State)
        }
        if (services != nullptr && services->query(*provider, *iid, out)) {
            std::lock_guard lk{st->mu};
            ++st->counters.api_queries;
            return S_OK;
        }
    }
    bool first_time = false;
    ConsoleApiQuery q{};
    {
        std::lock_guard lk{st->mu};
        ++st->counters.api_queries;
        ++st->counters.api_queries_unimplemented;
        if (provider != nullptr && iid != nullptr) {
            q.provider = guid_bytes(*provider);
            q.interface_id = guid_bytes(*iid);
            if (st->unimplemented.size() < ConsoleRuntimeProvider::kMaxRecordedQueries &&
                std::find(st->unimplemented.begin(), st->unimplemented.end(), q) == st->unimplemented.end()) {
                try {
                    st->unimplemented.push_back(q);
                    first_time = true;
                } catch (...) {
                }
            }
        }
    }
    if (first_time) {
        try {
            diagnose(core::DiagnosticCategory::UnresolvedImportSymbol,
                     "xgameruntime.dll!QueryApiImpl: runtime area not implemented: provider " +
                         console_guid_text(q.provider) + ", interface " + console_guid_text(q.interface_id));
        } catch (...) {
        }
    }
    return kNotSupported;
}

void WINAPI c_XErrorReport(HRESULT hr, const char* message) noexcept {
    State* const st = g_active.load(std::memory_order_acquire);
    if (st == nullptr) {
        return;
    }
    try {
        char head[16]{};
        (void)std::snprintf(head, sizeof(head), "0x%08lX", static_cast<unsigned long>(hr));
        std::string text{head};
        text += ": ";
        if (message != nullptr) {
            std::size_t n = 0;
            while (n < ConsoleRuntimeProvider::kMaxErrorReportLength && message[n] != '\0') {
                ++n;
            }
            text.append(message, n);
        }
        std::lock_guard lk{st->mu};
        ++st->counters.error_reports;
        if (st->error_reports.size() < ConsoleRuntimeProvider::kMaxRecordedErrorReports) {
            st->error_reports.push_back(std::move(text));
        }
    } catch (...) {
    }
}

// ---- d3d12_xs.dll ----------------------------------------------------------------------------------

// The console device (console_device.hpp): the title calls it through its own method table and
// object layout, so no PC device is ever handed out in its place. A failure (no hardware D3D12
// adapter, bad arguments) is a recorded refusal with its reason.
HRESULT WINAPI c_D3D12XboxCreateDevice(void* /*adapter*/, const void* parameters, const GUID* iid, void** out) noexcept {
    bump(&ConsoleRuntimeCounters::device_create_calls);
    State* const st = g_active.load(std::memory_order_acquire);
    console_gpu::ConsoleGraphics* const graphics = st != nullptr ? st->graphics.get() : nullptr;
    if (graphics == nullptr) {
        if (out != nullptr) {
            *out = nullptr;
        }
        return E_UNEXPECTED;
    }
    const HRESULT hr = graphics->create_device(parameters, iid, out);
    if (FAILED(hr)) {
        try {
            char head[16]{};
            (void)std::snprintf(head, sizeof(head), "0x%08lX", static_cast<unsigned long>(hr));
            diagnose(core::DiagnosticCategory::UnsupportedGraphicsCommandOrState,
                     "d3d12_xs.dll!D3D12XboxCreateDevice refused (" + std::string{head} + "): " + graphics->refusal_reason());
        } catch (...) {
        }
    }
    return hr;
}

// d3d12_xs!D3D12ConfigureVirtualMemoryX(config): the range graphics addresses fall in
// (console_device.hpp, configure_virtual_memory).
HRESULT WINAPI c_D3D12ConfigureVirtualMemoryX(void* config) noexcept {
    return console_gpu::configure_virtual_memory(config);
}

// d3d12_xs!D3D12SerializeRootSignature / D3D12SerializeVersionedRootSignature /
// D3D12CreateRootSignatureDeserializer (console_device.hpp; console_pipeline.cpp).
HRESULT WINAPI c_D3D12SerializeRootSignature(const void* desc, UINT version, void** blob, void** error) noexcept {
    return console_gpu::serialize_root_signature(desc, version, blob, error);
}

HRESULT WINAPI c_D3D12SerializeVersionedRootSignature(const void* desc, void** blob, void** error) noexcept {
    return console_gpu::serialize_versioned_root_signature(desc, blob, error);
}

HRESULT WINAPI c_D3D12CreateRootSignatureDeserializer(const void* blob, SIZE_T size, const GUID* iid, void** out) noexcept {
    return console_gpu::create_root_signature_deserializer(blob, size, iid, out);
}

struct Entry {
    std::string_view module;
    std::string_view name;
    std::uintptr_t address;
};

template <typename Fn>
std::uintptr_t fp(Fn fn) noexcept {
    return reinterpret_cast<std::uintptr_t>(fn);
}

}  // namespace

std::string console_guid_text(const std::array<std::uint8_t, 16>& b) {
    char buf[40]{};
    (void)std::snprintf(buf, sizeof(buf), "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", b[3], b[2],
                        b[1], b[0], b[5], b[4], b[7], b[6], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
    return std::string{buf};
}

core::Result<std::unique_ptr<ConsoleRuntimeProvider>> ConsoleRuntimeProvider::create() noexcept {
    return create(ConsoleRuntimeConfig{});
}

core::Result<std::unique_ptr<ConsoleRuntimeProvider>> ConsoleRuntimeProvider::create(
    const ConsoleRuntimeConfig& config) noexcept {
    if (config.capture.present_indices.size() > FrameCaptureConfig::kMaxPresentIndices) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidArgument,
                                                 "ConsoleRuntimeConfig: more capture indices than kMaxPresentIndices"));
    }
    if (config.max_error_texts > ConsoleRuntimeConfig::kHardMaxErrorTexts) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidArgument,
                                                 "ConsoleRuntimeConfig: max_error_texts above kHardMaxErrorTexts"));
    }
    if (config.fps_limit > 1000u) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidArgument,
                                                 "ConsoleRuntimeConfig: fps_limit above 1000"));
    }
    try {
        auto st = std::make_shared<State>();
        st->config = config;
        st->unimplemented.reserve(16u);
        return std::unique_ptr<ConsoleRuntimeProvider>(new ConsoleRuntimeProvider(std::move(st)));
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(core::ErrorCategory::OutOfMemory, "OOM creating ConsoleRuntimeProvider"));
    }
}

ConsoleRuntimeProvider::ConsoleRuntimeProvider(std::shared_ptr<State> state) noexcept : state_{std::move(state)} {}

ConsoleRuntimeProvider::~ConsoleRuntimeProvider() {
    on_guest_process_exit();
}

core::Status ConsoleRuntimeProvider::attach(const AbiProviderContext& ctx) noexcept {
    if (ctx.registry == nullptr) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "ConsoleRuntimeProvider::attach requires a registry"));
    }
    State* expected = nullptr;
    if (!g_active.compare_exchange_strong(expected, state_.get(), std::memory_order_acq_rel)) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidState,
                                                 "another ConsoleRuntimeProvider is attached in this host process"));
    }
    {
        std::lock_guard lk{state_->mu};
        state_->attached = true;
        state_->counters = ConsoleRuntimeCounters{};
        state_->unimplemented.clear();
        state_->error_reports.clear();
        state_->graphics_stats = console_gpu::GraphicsStats{};
        state_->gate_stats = console_gpu::MemoryGateStats{};
        state_->graphics_gaps.clear();
        state_->shader_paths.clear();
        state_->device_refusal.clear();
        state_->presentation = ConsolePresentation{};
        state_->services_stats = console_services::ServiceStats{};
        state_->service_gaps.clear();
        state_->input_stats = console_input::InputStats{};
        state_->input_gaps.clear();
        state_->memory_stats = console_memory::MemoryStats{};
        state_->memory_gaps.clear();
    }
    try {
        void* const exit_requested = ctx.process != nullptr ? ctx.process->exit_requested_event() : nullptr;
        state_->graphics =
            std::make_unique<console_gpu::ConsoleGraphics>(ctx.registry, state_->config, exit_requested, ctx.process);
    } catch (const std::bad_alloc&) {
        on_guest_process_exit();
        return std::unexpected(core::Error::make(core::ErrorCategory::OutOfMemory, "OOM creating the console graphics state"));
    }
    if (!state_->graphics->activate()) {
        on_guest_process_exit();
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidState,
                                                 "another console graphics state is active in this host process"));
    }
    // Title textures in the title's own memory: the core's backing / views / host views / claims and its
    // notifications, before guest code runs. A process without them (null, or UnsupportedFeature) keeps the
    // defaults (private memory, the component's own protection).
    if (ctx.process != nullptr) {
        try {
            auto gate = std::make_unique<console_gpu::ConsoleMemoryGate>(ctx.process);
            if (const auto st = ctx.process->set_guest_memory_observer(gate.get()); st.has_value()) {
                console_gpu::ConsoleMemoryGate* const g = gate.get();
                console_gpu::CoherencyEnvironment env;
                env.resolver = g->resolver();
                env.attach_gate = [g](console_gpu::ConsoleCoherency* c) { g->attach(c); };
                state_->memory_gate = std::move(gate);
                state_->gate_process = ctx.process;
                state_->graphics->set_coherency_environment(std::move(env));
            } else if (st.error().category != core::ErrorCategory::UnsupportedFeature) {
                on_guest_process_exit();
                return std::unexpected(st.error());
            }
        } catch (const std::bad_alloc&) {
            on_guest_process_exit();
            return std::unexpected(core::Error::make(core::ErrorCategory::OutOfMemory, "OOM creating the memory gate"));
        }
    }
    try {
        state_->services = std::make_unique<console_services::ConsoleServices>(ctx.registry, ctx.process);
    } catch (const std::bad_alloc&) {
        on_guest_process_exit();
        return std::unexpected(core::Error::make(core::ErrorCategory::OutOfMemory, "OOM creating the console service state"));
    }
    if (!state_->services->activate()) {
        on_guest_process_exit();
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidState,
                                                 "another console service state is active in this host process"));
    }
    state_->services->set_console_profile(state_->config.profile == core::TargetConsoleProfile::SeriesS
                                              ? console_services::ConsoleProfile::SeriesS
                                              : console_services::ConsoleProfile::SeriesX);
    if (state_->config.title_id != 0u) {
        state_->services->set_title_id(state_->config.title_id);
    }
    try {
        state_->services->set_title_storage(console_services::TitleStorage{
            state_->config.data_root, state_->config.store_id, state_->config.persistent_storage_bytes});
    } catch (const std::exception&) {
        on_guest_process_exit();
        return std::unexpected(core::Error::make(core::ErrorCategory::OutOfMemory, "OOM setting the title's storage"));
    }
    try {
        state_->input = std::make_unique<console_input::ConsoleInput>(state_->config.input_source);
    } catch (const std::bad_alloc&) {
        on_guest_process_exit();
        return std::unexpected(core::Error::make(core::ErrorCategory::OutOfMemory, "OOM creating the console input state"));
    }
    if (!state_->input->activate()) {
        on_guest_process_exit();
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidState,
                                                 "another console input state is active in this host process"));
    }
    try {
        state_->memory = std::make_unique<console_memory::ConsoleMemory>(ctx.registry, state_->config.profile);
    } catch (const std::bad_alloc&) {
        on_guest_process_exit();
        return std::unexpected(core::Error::make(core::ErrorCategory::OutOfMemory, "OOM creating the console memory state"));
    }
    if (!state_->memory->activate()) {
        on_guest_process_exit();
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidState,
                                                 "another console memory state is active in this host process"));
    }
    // The guest's virtual-memory limit is the profile's title budget, the limit XMemGetWorkingSetStatistics
    // reports (a test double of the process has none: UnsupportedFeature leaves its default).
    if (ctx.process != nullptr) {
        if (const auto st = ctx.process->set_title_memory_limit(console_memory::title_memory(state_->config.profile).title_limit);
            !st.has_value() && st.error().category != core::ErrorCategory::UnsupportedFeature) {
            on_guest_process_exit();
            return std::unexpected(st.error());
        }
    }
    std::vector<Entry> memory_entries;
    try {
        for (const auto& e : console_memory::memory_exports()) {
            memory_entries.push_back(Entry{console_memory::kMemoryModule, e.name, e.address});
        }
    } catch (const std::bad_alloc&) {
        on_guest_process_exit();
        return std::unexpected(core::Error::make(core::ErrorCategory::OutOfMemory, "OOM listing the console memory entry points"));
    }
    const Entry entries[] = {
        {kGameRuntimeModule, "XGameRuntimeInitialize", fp(&c_XGameRuntimeInitialize)},
        {kGameRuntimeModule, "XGameRuntimeUninitialize", fp(&c_XGameRuntimeUninitialize)},
        {kGameRuntimeModule, "InitializeApiImpl", fp(&c_InitializeApiImpl)},
        {kGameRuntimeModule, "InitializeApiImplEx", fp(&c_InitializeApiImplEx)},
        {kGameRuntimeModule, "InitializeApiImplEx2", fp(&c_InitializeApiImplEx2)},
        {kGameRuntimeModule, "UninitializeApiImpl", fp(&c_UninitializeApiImpl)},
        {kGameRuntimeModule, "QueryApiImpl", fp(&c_QueryApiImpl)},
        {kGameRuntimeModule, "XErrorReport", fp(&c_XErrorReport)},
        {kGraphicsModule, "D3D12XboxCreateDevice", fp(&c_D3D12XboxCreateDevice)},
        {kGraphicsModule, "D3D12ConfigureVirtualMemoryX", fp(&c_D3D12ConfigureVirtualMemoryX)},
        {kGraphicsModule, "D3D12SerializeRootSignature", fp(&c_D3D12SerializeRootSignature)},
        {kGraphicsModule, "D3D12SerializeVersionedRootSignature", fp(&c_D3D12SerializeVersionedRootSignature)},
        {kGraphicsModule, "D3D12CreateRootSignatureDeserializer", fp(&c_D3D12CreateRootSignatureDeserializer)},
        // A data import: the title reads the identifier at this address.
        {kGraphicsModule, "IID_ID3D12Device", reinterpret_cast<std::uintptr_t>(&kIidD3D12Device)},
    };
    std::vector<Entry> all(std::begin(entries), std::end(entries));
    all.insert(all.end(), memory_entries.begin(), memory_entries.end());
    try {
        for (const auto& e : console_gpu::texture_exports()) {
            all.push_back(Entry{console_gpu::kTextureModule, e.name, e.address});
        }
    } catch (const std::bad_alloc&) {
        on_guest_process_exit();
        return std::unexpected(core::Error::make(core::ErrorCategory::OutOfMemory, "OOM listing the texture library entry points"));
    }
    for (const auto& e : all) {
        if (auto s = ctx.registry->register_symbol(e.module, e.name, core::HostVirtAddr{e.address}); !s.has_value()) {
            on_guest_process_exit();
            return std::unexpected(s.error());
        }
        if (ctx.ledger != nullptr) {
            ImportRecord rec{};
            rec.provider = kProviderName;
            rec.module_name = e.module;
            rec.symbol_name = e.name;
            rec.disposition = ImportDisposition::Interposed;
            ctx.ledger->record(rec);
        }
    }
    // gameinput.dll!GameInputCreate: imported by ordinal 1 only.
    if (auto s = ctx.registry->register_ordinal(kInputModule, kInputCreateOrdinal,
                                                core::HostVirtAddr{console_input::console_input_create_address()});
        !s.has_value()) {
        on_guest_process_exit();
        return std::unexpected(s.error());
    }
    if (ctx.ledger != nullptr) {
        ImportRecord rec{};
        rec.provider = kProviderName;
        rec.module_name = kInputModule;
        rec.ordinal = kInputCreateOrdinal;
        rec.by_ordinal = true;
        rec.disposition = ImportDisposition::Interposed;
        ctx.ledger->record(rec);
    }
    return core::Status{};
}

void ConsoleRuntimeProvider::on_guest_process_exit() noexcept {
    State* expected = state_.get();
    (void)g_active.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
    // The guest's graphics objects end with the guest process; what they recorded stays readable.
    std::unique_ptr<console_gpu::ConsoleGraphics> graphics;
    std::unique_ptr<console_gpu::ConsoleMemoryGate> gate;
    GuestProcessServices* gate_process = nullptr;
    std::unique_ptr<console_services::ConsoleServices> services;
    std::unique_ptr<console_input::ConsoleInput> input;
    std::unique_ptr<console_memory::ConsoleMemory> memory;
    {
        std::lock_guard lk{state_->mu};
        state_->attached = false;
        graphics = std::move(state_->graphics);
        gate = std::move(state_->memory_gate);
        gate_process = std::exchange(state_->gate_process, nullptr);
        services = std::move(state_->services);
        input = std::move(state_->input);
        memory = std::move(state_->memory);
    }
    // The memory module ends with the guest process (blocks the title left are freed); what it counted
    // stays readable.
    if (memory != nullptr) {
        console_memory::MemoryStats stats{};
        std::vector<std::string> gaps;
        try {
            stats = memory->stats();
            gaps = memory->gaps();
        } catch (...) {
        }
        memory.reset();
        std::lock_guard lk{state_->mu};
        state_->memory_stats = stats;
        state_->memory_gaps = std::move(gaps);
    }
    // The input objects end with the guest process; what they counted stays readable.
    if (input != nullptr) {
        console_input::InputStats stats{};
        std::vector<std::string> gaps;
        try {
            stats = input->stats();
            gaps = input->gaps();
        } catch (...) {
        }
        input.reset();
        std::lock_guard lk{state_->mu};
        state_->input_stats = stats;
        state_->input_gaps = std::move(gaps);
    }
    // The service areas end first: an area may still hold work that refers to graphics objects.
    if (services != nullptr) {
        console_services::ServiceStats stats{};
        std::vector<std::string> gaps;
        try {
            stats = services->stats();
            gaps = services->gaps();
        } catch (...) {
        }
        services.reset();
        std::lock_guard lk{state_->mu};
        state_->services_stats = stats;
        state_->service_gaps = std::move(gaps);
    }
    // The core stops notifying the gate before the coherency component (inside the graphics objects) goes; the
    // gate goes after them (the component releases its host views through it).
    if (gate != nullptr && gate_process != nullptr) {
        (void)gate_process->set_guest_memory_observer(nullptr);
    }
    if (graphics != nullptr) {
        console_gpu::GraphicsStats stats{};
        std::vector<std::string> gaps;
        std::vector<std::string> paths;
        std::string refusal;
        ConsolePresentation presentation;
        // The GPU drained, the present hook told, the output and every object released, then what was
        // observed (the teardown's values included).
        graphics->shut_down();
        try {
            presentation = graphics->presentation();
            stats = graphics->stats();
            gaps = graphics->gaps();
            paths = graphics->shader_paths();
            refusal = graphics->refusal_reason();
        } catch (...) {
        }
        graphics.reset();
        console_gpu::MemoryGateStats gate_stats{};
        if (gate != nullptr) {
            gate_stats = gate->stats();  // after the component released its host views
            gate.reset();
            gate_stats.host_views_unmapped += gate_stats.host_views_live;  // the gate unmapped what was left
            gate_stats.host_views_live = 0;
        }
        std::lock_guard lk{state_->mu};
        state_->gate_stats = gate_stats;
        state_->graphics_stats = stats;
        state_->graphics_gaps = std::move(gaps);
        state_->shader_paths = std::move(paths);
        state_->device_refusal = std::move(refusal);
        state_->presentation = std::move(presentation);
    }
}

namespace {

void merge_graphics(ConsoleRuntimeCounters& c, const console_gpu::GraphicsStats& g) noexcept {
    c.device_create_refused = g.device_create_refused;
    c.devices_created = g.devices_created;
    c.fences_created = g.fences_created;
    c.queues_created = g.queues_created;
    c.allocators_created = g.allocators_created;
    c.lists_created = g.lists_created;
    c.resources_created = g.resources_created;
    c.descriptor_heaps_created = g.descriptor_heaps_created;
    c.root_signatures_created = g.root_signatures_created;
    c.pipelines_created = g.pipelines_created;
    c.pipeline_create_refused = g.pipeline_create_refused;
    c.shaders_path_a_plain = g.shaders_plain;
    c.shaders_path_a_additions = g.shaders_with_additions;
    c.shaders_refused = g.shaders_refused;
    c.draws_recorded = g.draws_recorded;
    c.heaps_created = g.heaps_created;
    c.placed_resources_created = g.placed_resources_created;
    c.resources_at_address = g.resources_at_address;
    c.placed_views_created = g.placed_views_created;
    c.texture_computers_created = g.texture_computers_created;
    c.texture_copies = g.texture_copies;
    c.diagnostic_swizzle_layouts = g.diagnostic_swizzle_layouts;
    c.dispatches_recorded = g.dispatches_recorded;
    c.host_adapter_memory = g.adapter_memory;
    c.title_buffer_bytes_in_place = g.title_buffer_bytes_in_place;
    c.title_buffer_bytes_over_bus = g.title_buffer_bytes_over_bus;
    c.graphics_method_gap_calls = g.method_gap_calls;
    auto& t = c.title_textures;
    const auto& k = g.coherency;
    t.textures = g.title_textures_coherent;
    t.uploads = k.uploads;
    t.bytes_uploaded = k.bytes_uploaded;
    t.upload_ns = k.upload_ns;
    t.uploads_avoided = k.uploads_avoided;
    t.readbacks = k.readbacks;
    t.bytes_read_back = k.bytes_read_back;
    t.readback_ns = k.readback_ns;
    t.readbacks_avoided = k.readbacks_avoided;
    t.fence_waits = k.fence_waits;
    t.fence_wait_ns = k.fence_wait_ns;
    t.to_gpu_owned = k.to_gpu_owned;
    t.to_cpu_owned = k.to_cpu_owned;
    t.cpu_dirtied = k.cpu_dirtied;
    t.cpu_synchronised = k.cpu_synchronised;
    t.protection_changes = k.protection_changes;
    t.faults = k.faults;
    t.fault_waits = k.fault_waits;
    t.cpu_access_prepared = k.cpu_access_prepared;
    t.stalled_waits = k.stalled_waits;
    t.alias_synchronisations = k.alias_synchronisations;
    t.protect_ns = k.protect_ns;
    t.claims = k.claims;
    t.claim_ns = k.claim_ns;
    t.claims_refused = k.claims_refused;
    t.pages_write_watched = k.pages_write_watched;
    t.pages_hashed = k.pages_hashed;
}

void merge_gate(ConsoleRuntimeCounters& c, const console_gpu::MemoryGateStats& s) noexcept {
    c.title_textures.host_views_mapped = s.host_views_mapped;
    c.title_textures.host_views_unmapped = s.host_views_unmapped;
}

void merge_services(ConsoleRuntimeCounters& c, const console_services::ServiceStats& s) noexcept {
    c.api_queries_served = s.areas_served;
    c.service_method_gap_calls = s.method_gap_calls;
}

void merge_memory(ConsoleRuntimeCounters& c, const console_memory::MemoryStats& s) noexcept {
    c.memory_virtual_allocations = s.virtual_allocations;
    c.memory_virtual_refused = s.virtual_refused;
    c.memory_blocks_allocated = s.blocks_allocated;
    c.memory_blocks_open = s.blocks_open;
    c.memory_allocation_hook_calls = s.allocation_hook_calls;
    c.memory_working_set_queries = s.working_set_queries;
    c.memory_method_gap_calls = s.method_gap_calls;
}

void merge_input(ConsoleRuntimeCounters& c, const console_input::InputStats& s) noexcept {
    c.input_interface_requests = s.interface_requests;
    c.input_readings_handed = s.readings_handed;
    c.input_no_reading_results = s.no_reading_results;
    c.input_method_gap_calls = s.method_gap_calls;
    c.input_readings_open = s.readings_open;
}

}  // namespace

ConsoleRuntimeCounters ConsoleRuntimeProvider::counters() const noexcept {
    std::lock_guard lk{state_->mu};
    ConsoleRuntimeCounters c = state_->counters;
    if (state_->graphics != nullptr) {
        try {
            merge_graphics(c, state_->graphics->stats());
        } catch (...) {
        }
    } else {
        merge_graphics(c, state_->graphics_stats);
    }
    merge_gate(c, state_->memory_gate != nullptr ? state_->memory_gate->stats() : state_->gate_stats);
    if (state_->services != nullptr) {
        try {
            merge_services(c, state_->services->stats());
        } catch (...) {
        }
    } else {
        merge_services(c, state_->services_stats);
    }
    if (state_->input != nullptr) {
        try {
            merge_input(c, state_->input->stats());
        } catch (...) {
        }
    } else {
        merge_input(c, state_->input_stats);
    }
    if (state_->memory != nullptr) {
        try {
            merge_memory(c, state_->memory->stats());
        } catch (...) {
        }
    } else {
        merge_memory(c, state_->memory_stats);
    }
    return c;
}

std::vector<std::string> ConsoleRuntimeProvider::unimplemented_memory_calls() const {
    std::lock_guard lk{state_->mu};
    return state_->memory != nullptr ? state_->memory->gaps() : state_->memory_gaps;
}

std::vector<std::string> ConsoleRuntimeProvider::unimplemented_input_methods() const {
    std::lock_guard lk{state_->mu};
    return state_->input != nullptr ? state_->input->gaps() : state_->input_gaps;
}

std::vector<std::string> ConsoleRuntimeProvider::unimplemented_service_methods() const {
    std::lock_guard lk{state_->mu};
    return state_->services != nullptr ? state_->services->gaps() : state_->service_gaps;
}

std::vector<std::string> ConsoleRuntimeProvider::unimplemented_device_methods() const {
    std::lock_guard lk{state_->mu};
    return state_->graphics != nullptr ? state_->graphics->gaps() : state_->graphics_gaps;
}

std::vector<std::string> ConsoleRuntimeProvider::console_shader_paths() const {
    std::lock_guard lk{state_->mu};
    return state_->graphics != nullptr ? state_->graphics->shader_paths() : state_->shader_paths;
}

ConsolePresentation ConsoleRuntimeProvider::presentation() const {
    std::lock_guard lk{state_->mu};
    return state_->graphics != nullptr ? state_->graphics->presentation() : state_->presentation;
}

HostObjectRetention ConsoleRuntimeProvider::unreleased_host_objects() const {
    std::lock_guard lk{state_->mu};
    HostObjectRetention r{};
    const ConsolePresentation& p = state_->presentation;
    if (state_->graphics != nullptr || !p.host_device_created || !p.torn_down) {
        return r;  // nothing evaluated: no console host device in this run, or not torn down yet
    }
    r.evaluated = true;
    r.d3d12_children_complete = false;
    if (p.host_device_references_left != 0u) {
        r.by_kind.push_back(UnreleasedHostObjects{"ID3D12Device", 1u});
    }
    if (p.host_objects_abandoned != 0u) {
        r.by_kind.push_back(UnreleasedHostObjects{"console presentation objects", p.host_objects_abandoned});
    }
    for (const auto& k : r.by_kind) {
        r.total += k.count;
    }
    return r;
}

std::string ConsoleRuntimeProvider::device_refusal_reason() const {
    std::lock_guard lk{state_->mu};
    return state_->graphics != nullptr ? state_->graphics->refusal_reason() : state_->device_refusal;
}

std::vector<ConsoleApiQuery> ConsoleRuntimeProvider::unimplemented_api_queries() const {
    std::lock_guard lk{state_->mu};
    return state_->unimplemented;
}

std::vector<std::string> ConsoleRuntimeProvider::error_reports() const {
    std::lock_guard lk{state_->mu};
    return state_->error_reports;
}

}  // namespace pz::abi
