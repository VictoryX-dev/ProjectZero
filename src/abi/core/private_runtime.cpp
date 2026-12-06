// SPDX-License-Identifier: GPL-3.0-or-later
#include "private_runtime.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <intrin.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <functional>
#include <map>
#include <new>
#include <optional>
#include <set>
#include <string>
#include <tuple>

#include "pz/exec/pe_parser.hpp"
#include "pz/exec/static_tls.hpp"
#include "pz/exec/win32_shim_internal.hpp"
#include "pz/kernel/guest_thread.hpp"

#include "pz/abi/guest_process.hpp"

#include "private_internal.hpp"

namespace pz::abi::detail {

namespace priv {

// ---- Small helpers -------------------------------------------------------------------------------------

PrivateRuntimeState* state_of(GuestRuntime* rt) noexcept {
    return (rt != nullptr) ? rt->priv : nullptr;
}

PrivateRuntimeState* cur() noexcept {
    return state_of(current_runtime());
}

void set_err(DWORD e) noexcept {
    exec::shim_internal::set_guest_last_error(e);
    ::SetLastError(e);
}

constexpr std::string_view kRuntimeNames[] = {
    "ucrtbase", "vcruntime140", "vcruntime140_1", "msvcp140", "msvcp140_1", "msvcp140_2",
    "msvcp140_atomic_wait", "msvcp140_codecvt_ids", "concrt140",
};

// Private-runtime module a DLL name binds to ("" when it is not a runtime DLL).
std::string runtime_target(std::string_view dll) {
    const std::string n = normalize_dll_name(dll);
    if (n.starts_with("api-ms-win-crt-")) {
        return "ucrtbase";
    }
    for (const auto r : kRuntimeNames) {
        if (n == r) {
            return n;
        }
    }
    return {};
}

std::string leaf_of(std::wstring_view p) {
    const std::size_t pos = p.find_last_of(L"\\/");
    return narrow_acp((pos == std::wstring_view::npos) ? p : p.substr(pos + 1u));
}

const PrivateModule* by_norm_name(const PrivateRuntimeState& st, std::string_view norm) noexcept {
    for (const auto& m : st.modules) {
        if (m.name == norm) {
            return &m;
        }
    }
    return nullptr;
}

PrivateModule* by_base(PrivateRuntimeState& st, const void* h) noexcept {
    const auto a = reinterpret_cast<std::uintptr_t>(h);
    for (auto& m : st.modules) {
        if (m.base == a) {
            return &m;
        }
    }
    return nullptr;
}

bool caller_is_private(const void* ret) noexcept {
    GuestRuntime* const rt = current_runtime();
    return rt != nullptr && private_module_for(*rt, ret) != nullptr;
}

bool caller_is_guest_module(const void* ret) noexcept {
    const GuestRuntime* const rt = current_runtime();
    return rt != nullptr && rt->priv != nullptr && rt->guest_module_base_for(ret) != 0u;
}

void log_dynamic(std::string_view kind, std::string_view module, std::string_view symbol, bool ok) noexcept {
    PrivateRuntimeState* const st = cur();
    if (st == nullptr) {
        return;
    }
    try {
        std::lock_guard lock{st->mutex};
        if (st->dynamic.size() >= 4096u) {
            return;
        }
        for (const auto& r : st->dynamic) {
            if (r.module == module && r.symbol == symbol && r.importer == kind) {
                return;
            }
        }
        st->dynamic.push_back(InventoryRow{std::string{kind}, std::string{module}, std::string{symbol},
                                           ok ? "resolved" : "NULL (refused or absent)"});
    } catch (...) {
    }
}

}  // namespace priv

using namespace priv;

namespace {

// ---- Guarded DllMain calls -------------------------------------------------------------------------------

using DllMainFn = BOOL(WINAPI*)(HINSTANCE, DWORD, LPVOID);

struct DllCall {
    std::uintptr_t entry;
    std::uintptr_t base;
    DWORD reason;
    void* reserved;
    BOOL result;
    DWORD code;
    int faulted;
};

DWORD capture_code(DWORD code, DllCall* c) noexcept {
    c->code = code;
    return EXCEPTION_EXECUTE_HANDLER;
}

int guarded_dllmain(DllCall* c) noexcept {
    __try {
        c->result = reinterpret_cast<DllMainFn>(c->entry)(reinterpret_cast<HINSTANCE>(c->base), c->reason, c->reserved);
        return 0;
    } __except (capture_code(GetExceptionCode(), c)) {
        return 1;
    }
}

void dllmain_call(void* p) noexcept {
    auto* const c = static_cast<DllCall*>(p);
    c->faulted = guarded_dllmain(c);
}

// X4: a DllMain attach / thread-detach call runs under the guest-callback anchor when the thread armed it
// (run_anchored_init, the exit phase of a thread that does not own the exit). True when the call ended the
// thread (or an earlier call of the armed phase did and this one was not made): the caller stops and returns.
bool anchored_dllmain(DllCall* c) noexcept {
    return exec::run_anchored_guest_callback(&dllmain_call, c);
}

// ---- DllMain lifecycle gate --------------------------------------------------------------------------------

constexpr std::uint32_t kStatusDllInitFailed = 0xC0000142u;

// No private module entry point runs after a fatal end of the guest (unhandled fault, fast-fail,
// TerminateProcess(self), heap corruption: natively the process is gone) or once the host is
// quarantined (a stranded guest thread may still be inside a private module).
bool entry_points_allowed(const GuestRuntime& rt) noexcept {
    return !rt.fatal_end.load(std::memory_order_acquire) && GuestProcess::host_quarantine_stranded_threads() == 0u;
}

void private_process_detach_modules(void* arg) noexcept {
    // Only POD state on this frame: the phase may be abandoned through RtlRestoreContext, which runs no
    // destructor (a checked iterator of a debug build would stay registered with the vector).
    PrivateRuntimeState* const st = static_cast<GuestRuntime*>(arg)->priv;
    PrivateModule* const mods = st->modules.data();
    for (std::size_t i = st->modules.size(); i-- > 0u;) {
        PrivateModule& m = mods[i];
        if (!m.process_attached || m.entry == 0u) {
            continue;
        }
        DllCall c{m.entry, m.base, DLL_PROCESS_DETACH, reinterpret_cast<void*>(1), FALSE, 0u, 0};
        (void)guarded_dllmain(&c);
        m.process_attached = false;
    }
    st->process_detached.store(true, std::memory_order_relaxed);
}

void private_process_detach(GuestRuntime& rt) noexcept {
    if (rt.priv == nullptr) {
        return;
    }
    // V3B-2: a lock orphaned by a thread the exit ended ends the detach phase (and the guest) where natively
    // the process ends; the remaining modules are not notified.
    (void)run_exit_owner_phase(rt, "DLL_PROCESS_DETACH", &private_process_detach_modules, &rt);
}


// The host's system directory, from the API (any length); empty if it cannot be determined.
std::filesystem::path system_dir() {
    const UINT need = ::GetSystemDirectoryW(nullptr, 0u);  // size including the terminator
    if (need == 0u) {
        return {};
    }
    std::wstring buf(need, L'\0');
    const UINT n = ::GetSystemDirectoryW(buf.data(), need);
    if (n == 0u || n >= need) {
        return {};
    }
    buf.resize(n);
    return std::filesystem::path{buf};
}

std::string classify(GuestRuntime& rt, PrivateRuntimeState& st, std::string_view module, std::string_view symbol,
                     std::uintptr_t addr) {
    for (const auto& m : st.modules) {
        if (m.base != 0u && addr >= m.base && addr - m.base < m.size) {
            return "private-module:" + m.file_name;
        }
    }
    if (const auto it = st.override_names.find(addr); it != st.override_names.end()) {
        return "interposed:" + std::string{kProviderPrivate};
    }
    static_cast<void>(module);  // R2: no name-based (wholesale) attribution any more: by address only
    static_cast<void>(symbol);
    std::lock_guard lock{rt.mutex};
    if (const auto it = rt.address_dispositions.find(addr); it != rt.address_dispositions.end()) {
        return std::string{it->second.first == ImportDisposition::Interposed ? "interposed:" : "host-forwarded:"} +
               it->second.second;
    }
    return "unattributed";
}

void inventory_imports(GuestRuntime& rt, PrivateRuntimeState& st, exec::HostImportRegistry& reg,
                       const exec::ParsedPeImage& image, std::string_view importer) {
    for (const auto& im : image.imports) {
        for (const auto& s : im.symbols) {
            auto r = s.by_ordinal ? reg.resolve_ordinal(im.module_name, s.ordinal) : reg.resolve(im.module_name, s.name);
            const std::string sym = s.by_ordinal ? "#" + std::to_string(s.ordinal) : s.name;
            st.inventory.push_back(InventoryRow{
                std::string{importer}, im.module_name, sym,
                r.has_value() ? classify(rt, st, im.module_name, s.name, static_cast<std::uintptr_t>(r->value()))
                              : "UNRESOLVED"});
        }
    }
}

// ---- Exit-family interposers ---------------------------------------------------------------------------------
// The private ucrtbase's exit() and quick_exit() run the atexit handlers and the static and
// thread_local destructors themselves before they call ExitProcess, so the providers must hear of
// the exit begin (AbiProvider::on_guest_exit_begin: e.g. the GPU drain) before the runtime's own
// function starts. Every import of these functions - from the EXE, guest DLLs and the other
// private modules - is bound to the interposers below; calls inside ucrtbase itself never start a
// normal exit except through ExitProcess, which pz_kernel32 handles (it signals the exit begin
// first when nothing did). _exit/_Exit run no guest callbacks and end in ExitProcess.

enum ExitFamily : std::size_t { kFamExit = 0, kFamQuickExit, kFamAbort, kFamTerminate, kFamCount };
constexpr std::string_view kExitFamilyNames[kFamCount] = {"exit", "quick_exit", "abort", "terminate"};
static_assert(std::tuple_size_v<decltype(PrivateRuntimeState::exit_family)> == kFamCount);

using ExitFn = void(__cdecl*)(int);
using VoidFn = void(__cdecl*)();

std::uintptr_t real_exit_family(std::size_t i) noexcept {
    const PrivateRuntimeState* const st = cur();
    return st != nullptr ? st->exit_family[i] : 0u;
}

// Not noexcept: the runtime's functions run guest callbacks that may raise through this frame.
[[noreturn]] void __cdecl pe_exit(int code) {
    if (GuestRuntime* const rt = current_runtime(); rt != nullptr) {
        begin_private_runtime_exit(*rt, static_cast<std::uint32_t>(code));
    }
    if (const auto f = reinterpret_cast<ExitFn>(real_exit_family(kFamExit)); f != nullptr) {
        f(code);
    }
    terminate_guest_process(ExitCause::ExitRequested, static_cast<std::uint32_t>(code), ExitFlavor::Immediate);
}

[[noreturn]] void __cdecl pe_quick_exit(int code) {
    if (GuestRuntime* const rt = current_runtime(); rt != nullptr) {
        begin_private_runtime_exit(*rt, static_cast<std::uint32_t>(code));
    }
    if (const auto f = reinterpret_cast<ExitFn>(real_exit_family(kFamQuickExit)); f != nullptr) {
        f(code);
    }
    terminate_guest_process(ExitCause::ExitRequested, static_cast<std::uint32_t>(code), ExitFlavor::Immediate);
}

[[noreturn]] void __cdecl pe_abort() {
    note_private_runtime_abort();
    if (const auto f = reinterpret_cast<VoidFn>(real_exit_family(kFamAbort)); f != nullptr) {
        f();
    }
    terminate_guest_process(ExitCause::AbortOrTerminate, kAbortExitCode, ExitFlavor::Immediate);
}

[[noreturn]] void __cdecl pe_terminate() {
    note_private_runtime_abort();
    if (const auto f = reinterpret_cast<VoidFn>(real_exit_family(kFamTerminate)); f != nullptr) {
        f();
    }
    terminate_guest_process(ExitCause::AbortOrTerminate, kAbortExitCode, ExitFlavor::Immediate);
}

// Binds imports of `m`'s DLL name to its exports. A module resolver looks names and ordinals up in
// the loader's own export table of the module (following forwarders), so the thousands of exports
// of the runtime DLLs are not copied into the registry for every guest process. Exact entries an
// earlier provider registered under the same DLL name would take precedence over a resolver, so
// they are rebound to the module's own exports.
bool bind_module_exports(exec::HostImportRegistry& reg, exec::ModuleLoader& loader, const PrivateModule& m) {
    const exec::ModuleHandle handle = m.handle;
    exec::ModuleLoader* const ld = &loader;
    exec::HostImportRegistry* const registry = &reg;
    auto st = reg.register_module_resolver(
        m.file_name, exec::ModuleResolverMatch::ExactName,
        [ld, registry, handle](const exec::ModuleImportRequest& req) -> core::Result<core::HostVirtAddr> {
            auto r = req.by_ordinal ? ld->resolve_export_by_ordinal(handle, req.ordinal)
                                    : ld->resolve_export_with_forwarding(handle, req.symbol_name, *registry);
            if (!r.has_value()) {
                return std::unexpected(r.error());
            }
            return core::HostVirtAddr{r->value()};
        });
    if (!st.has_value()) {
        return false;
    }
    std::vector<std::string> named;
    std::vector<std::uint16_t> ordinals;
    reg.for_each_symbol([&](std::string_view mod, std::string_view sym) {
        if (iequals_ascii(normalize_dll_name(mod), m.name)) {
            named.emplace_back(sym);
        }
    });
    reg.for_each_ordinal([&](std::string_view mod, std::uint16_t ord) {
        if (iequals_ascii(normalize_dll_name(mod), m.name)) {
            ordinals.push_back(ord);
        }
    });
    for (const auto& sym : named) {
        const auto r = loader.resolve_export_with_forwarding(handle, sym, reg);
        if (r.has_value() && !reg.register_symbol(m.file_name, sym, core::HostVirtAddr{r->value()}).has_value()) {
            return false;
        }
    }
    for (const std::uint16_t ord : ordinals) {
        const auto r = loader.resolve_export_by_ordinal(handle, ord);
        if (r.has_value() && !reg.register_ordinal(m.file_name, ord, core::HostVirtAddr{r->value()}).has_value()) {
            return false;
        }
    }
    return true;
}

// Rebinds ucrtbase.dll's exit family in the registry to the interposers (after ucrtbase's exports
// were registered and before any module that imports them is bound).
bool interpose_exit_family(GuestRuntime& rt, PrivateRuntimeState& st, exec::HostImportRegistry& reg,
                           std::string_view ucrt_file, PrivateLoadFailure& failure) {
    const std::uintptr_t thunks[kFamCount] = {fp(&pe_exit), fp(&pe_quick_exit), fp(&pe_abort), fp(&pe_terminate)};
    for (std::size_t i = 0; i < kFamCount; ++i) {
        const auto real = reg.resolve(ucrt_file, kExitFamilyNames[i]);
        if (!real.has_value()) {
            failure = {std::string{ucrt_file}, std::string{kExitFamilyNames[i]}, "runtime export not found"};
            return false;
        }
        st.exit_family[i] = static_cast<std::uintptr_t>(real->value());
        if (!reg.register_symbol(ucrt_file, kExitFamilyNames[i], core::HostVirtAddr{thunks[i]}).has_value()) {
            failure = {std::string{ucrt_file}, std::string{kExitFamilyNames[i]}, "register_symbol failed"};
            return false;
        }
        rt.record_import(kProviderPrivate, ucrt_file, kExitFamilyNames[i], 0u, false, ImportDisposition::Interposed,
                         thunks[i]);
        st.override_names.emplace(thunks[i], std::string{kExitFamilyNames[i]});
    }
    return true;
}

// ---- Gate G3 instrumentation: the EXE's initializer tables ------------------------------------------------
// Gate G3's criterion is "C/C++ initializers (_initterm_e / _initterm) completed", with the initializer
// counts as evidence. The guest EXE's own imports of these two functions (its CRT startup runs the
// EXE's C and C++ initializer tables through them) are bound to the two loops below; every other
// import of them - by the private runtime modules themselves - binds to the private ucrtbase. The
// loops walk the range exactly as ucrtbase does and keep no runtime state: _initterm advances one
// entry at a time from first until it reaches last (first != last; no null or ordering check) and
// calls every non-null entry; _initterm_e does the same with int-returning entries and stops at (and
// returns) the first non-zero result. A null first, a reversed range or a last that is not a whole
// number of entries past first therefore runs off the table as natively: the read faults in the
// loop and the fault reaches the caller's handlers (the table counts as started, not completed).
// The entries run on the calling guest thread. Nothing is held while an entry runs (no lock, no
// object with a destructor): an entry may fault, throw, or leave through the exit anchor (exit() in
// a static initializer), which runs no destructor.
// Not noexcept, and no handler in the loops (ucrtbase's _initterm has none either: its unwind data
// carries no handler): a C++ exception from an entry unwinds through the loop to the caller's frames.
// A caller built with /EHsc (the EXE's CRT startup and ordinary guest code) treats the extern "C"
// _initterm as non-throwing and places the call outside every try state, so no catch receives the
// exception: it is unhandled, the C++ runtime's unhandled-exception path calls terminate(), abort()
// with _CALL_REPORTFAULT ends the process with __fastfail (0xC0000409) - natively and in the guest
// (measured: the same try/catch around _initterm built with /EHs catches the exception through the
// native _initterm and through these loops).
// The loops are generated per guest as machine code placed as code of its private ucrtbase (see
// make_initializer_loops below), so that RtlPcToFileHeader, GetModuleHandleEx(FROM_ADDRESS),
// RtlLookupFunctionEntry and VirtualQuery answer about _initterm / _initterm_e (and about the return
// address an entry sees) as natively: the private ucrtbase. The two C++ functions below are the same
// loops in host code, bound only when the block cannot be placed.

using InitFn = void(__cdecl*)();
using InitFnE = int(__cdecl*)();

void pg_note_table_started() noexcept {
    if (GuestRuntime* const rt = current_runtime(); rt != nullptr) {
        rt->initializer_tables_started.fetch_add(1u, std::memory_order_relaxed);
        rt->note_main_thread_activity();
    }
}

void pg_note_entry_ran() noexcept {
    if (GuestRuntime* const rt = current_runtime(); rt != nullptr) {
        rt->initializer_entries_run.fetch_add(1u, std::memory_order_relaxed);
    }
}

void pg_note_table_completed() noexcept {
    if (GuestRuntime* const rt = current_runtime(); rt != nullptr) {
        rt->initializer_tables_completed.fetch_add(1u, std::memory_order_relaxed);
    }
}

void __cdecl pg_initterm(InitFn* first, InitFn* last) {
    GuestRuntime* const rt = current_runtime();
    if (rt != nullptr) {
        rt->initializer_tables_started.fetch_add(1u, std::memory_order_relaxed);
        rt->note_main_thread_activity();
    }
    // Addresses, not pointer arithmetic: the walk must not be turned into a trip count (a last that is
    // not a whole number of entries past first never ends it), and each entry is read as it is reached.
    const auto end = reinterpret_cast<std::uintptr_t>(last);
    for (auto at = reinterpret_cast<std::uintptr_t>(first); at != end; at += sizeof(InitFn)) {
        const InitFn fn = *reinterpret_cast<const volatile InitFn*>(at);
        if (fn != nullptr) {
            fn();
            if (rt != nullptr) {
                rt->initializer_entries_run.fetch_add(1u, std::memory_order_relaxed);
            }
        }
    }
    if (rt != nullptr) {
        rt->initializer_tables_completed.fetch_add(1u, std::memory_order_relaxed);
    }
}

int __cdecl pg_initterm_e(InitFnE* first, InitFnE* last) {
    GuestRuntime* const rt = current_runtime();
    if (rt != nullptr) {
        rt->initializer_tables_started.fetch_add(1u, std::memory_order_relaxed);
        rt->note_main_thread_activity();
    }
    const auto end = reinterpret_cast<std::uintptr_t>(last);
    for (auto at = reinterpret_cast<std::uintptr_t>(first); at != end; at += sizeof(InitFnE)) {
        const InitFnE fn = *reinterpret_cast<const volatile InitFnE*>(at);
        if (fn != nullptr) {
            const int r = fn();
            if (rt != nullptr) {
                rt->initializer_entries_run.fetch_add(1u, std::memory_order_relaxed);
            }
            if (r != 0) {
                return r;  // the table did not complete; the caller (the EXE's CRT startup) fails
            }
        }
    }
    if (rt != nullptr) {
        rt->initializer_tables_completed.fetch_add(1u, std::memory_order_relaxed);
    }
    return 0;
}

// ---- The generated loops (V3A-22 (c)) ----
// One page, allocated within 4 GB above the private ucrtbase (RVAs of unwind data are 32-bit), holding:
//   +0x000 _initterm(first, last)     push rbx; push rsi; sub rsp,28h; rbx=first; rsi=last; note started;
//                                     while (rbx != rsi) { rax=[rbx]; if (rax) { call rax; note entry } rbx+=8 }
//                                     note completed; add rsp,28h; pop rsi; pop rbx; ret
//   +0x060 _initterm_e(first, last)   the same; the entry's int result kept at [rsp+20h] across the note, a
//                                     non-zero one returned at once (table not completed); 0 after the table
//   +0x0E0 UNWIND_INFO (shared)       version 1, no handler, prolog 6 bytes: alloc 28h @6, push rsi @2, push rbx @1
//   +0x0F0 RUNTIME_FUNCTION[2]        registered with RtlAddFunctionTable, base = the private ucrtbase
// Exactly the loops above (first != last, entries read as reached), no handler: a fault reading the table and an
// exception from an entry unwind through the loop's frame to the caller, as through ucrtbase's _initterm. The
// notes are host calls made between entries; nothing of the host is on the stack while an entry runs. The page
// is read-only and executable once written; teardown (unload) deletes the table and frees it.
// Suspension (X12): for SuspendThread's safe-point rule the block and pg_note_* are host code (the guest's module
// ranges hold neither), so a thread stopped there is resumed and looked at again until its PC is in guest code (the
// next entry, or the caller after the loop) or the 1 s bound is reached. Nothing is held there either way: the loops
// take no lock and allocate nothing, and the notes are relaxed atomic adds and reads of constant-initialized
// thread-locals.
constexpr std::size_t kLoopE = 0x60u;
constexpr std::size_t kUnwind = 0xE0u;
constexpr std::size_t kTable = 0xF0u;

struct Emit {
    std::uint8_t* p;
    std::size_t at;
    void b(std::initializer_list<std::uint8_t> bytes) noexcept {
        for (const std::uint8_t x : bytes) {
            p[at++] = x;
        }
    }
    void call_abs(const void* fn) noexcept {  // mov rax, imm64; call rax
        b({0x48u, 0xB8u});
        const auto v = reinterpret_cast<std::uint64_t>(fn);
        std::memcpy(p + at, &v, sizeof(v));
        at += sizeof(v);
        b({0xFFu, 0xD0u});
    }
    std::size_t jcc(std::uint8_t op) noexcept {  // rel8 patched by land()
        b({op, 0x00u});
        return at - 1u;
    }
    void land(std::size_t rel_at, std::size_t target) noexcept {
        p[rel_at] = static_cast<std::uint8_t>(static_cast<std::int8_t>(static_cast<std::ptrdiff_t>(target) -
                                                                       static_cast<std::ptrdiff_t>(rel_at + 1u)));
    }
};

std::size_t emit_loop(std::uint8_t* code, bool with_result) noexcept {
    Emit e{code, 0u};
    e.b({0x53u, 0x56u, 0x48u, 0x83u, 0xECu, 0x28u});  // push rbx; push rsi; sub rsp,28h   (prolog: 6 bytes)
    e.b({0x48u, 0x8Bu, 0xD9u, 0x48u, 0x8Bu, 0xF2u});  // mov rbx,rcx; mov rsi,rdx
    e.call_abs(reinterpret_cast<const void*>(&pg_note_table_started));
    const std::size_t loop = e.at;
    e.b({0x48u, 0x3Bu, 0xDEu});                      // cmp rbx,rsi
    const std::size_t to_done = e.jcc(0x74u);        // je done
    e.b({0x48u, 0x8Bu, 0x03u, 0x48u, 0x85u, 0xC0u});  // mov rax,[rbx]; test rax,rax
    const std::size_t to_next = e.jcc(0x74u);        // je next
    e.b({0xFFu, 0xD0u});                             // call rax
    std::size_t to_out = 0u;
    if (with_result) {
        e.b({0x89u, 0x44u, 0x24u, 0x20u});            // mov [rsp+20h],eax
        e.call_abs(reinterpret_cast<const void*>(&pg_note_entry_ran));
        e.b({0x8Bu, 0x44u, 0x24u, 0x20u, 0x85u, 0xC0u});  // mov eax,[rsp+20h]; test eax,eax
        to_out = e.jcc(0x75u);                       // jne out
    } else {
        e.call_abs(reinterpret_cast<const void*>(&pg_note_entry_ran));
    }
    e.land(to_next, e.at);
    e.b({0x48u, 0x83u, 0xC3u, 0x08u});               // add rbx,8
    const std::size_t back = e.jcc(0xEBu);           // jmp loop
    e.land(back, loop);
    e.land(to_done, e.at);
    e.call_abs(reinterpret_cast<const void*>(&pg_note_table_completed));
    if (with_result) {
        e.b({0x33u, 0xC0u});                         // xor eax,eax
        e.land(to_out, e.at);
    }
    e.b({0x48u, 0x83u, 0xC4u, 0x28u, 0x5Eu, 0x5Bu, 0xC3u});  // add rsp,28h; pop rsi; pop rbx; ret (epilog)
    return e.at;
}

// A free 64 KB-aligned address in [lo, hi) where kInitLoopsBlockSize bytes are allocated read-write, or nullptr.
void* alloc_between(std::uintptr_t lo, std::uintptr_t hi) noexcept {
    SYSTEM_INFO si{};
    ::GetSystemInfo(&si);
    const std::uintptr_t g = si.dwAllocationGranularity != 0u ? si.dwAllocationGranularity : 0x10000u;
    std::uintptr_t a = (lo + g - 1u) / g * g;
    for (int tries = 0; tries < 65536 && a >= lo && a + kInitLoopsBlockSize <= hi; ++tries) {
        MEMORY_BASIC_INFORMATION q{};
        if (::VirtualQuery(reinterpret_cast<const void*>(a), &q, sizeof(q)) < sizeof(q)) {
            return nullptr;
        }
        if (q.State == MEM_FREE) {
            if (void* const v = ::VirtualAlloc(reinterpret_cast<void*>(a), kInitLoopsBlockSize, MEM_RESERVE | MEM_COMMIT,
                                               PAGE_READWRITE);
                v != nullptr) {
                return v;
            }
            a += g;
            continue;
        }
        const std::uintptr_t next = reinterpret_cast<std::uintptr_t>(q.BaseAddress) + q.RegionSize;
        a = (std::max(next, a + 1u) + g - 1u) / g * g;
    }
    return nullptr;
}

// Generates the loops for this guest (once). nullptr: placed. Otherwise why they cannot be placed; the caller binds
// the host-code loops and records it.
const char* make_initializer_loops(PrivateRuntimeState& st) noexcept {
    if (st.init_loops != 0u) {
        return nullptr;
    }
    const PrivateModule* const ucrt = by_norm_name(st, "ucrtbase");
    if (ucrt == nullptr || ucrt->base == 0u) {
        return "the private ucrtbase is not mapped";
    }
    const std::uintptr_t lo = ucrt->base + static_cast<std::uintptr_t>(ucrt->size);
    const std::uintptr_t hi = ucrt->base + 0xFFFF0000ull;
    void* const block = alloc_between(lo, hi > lo ? hi : lo);
    if (block == nullptr) {
        return "no free address within 4 GB above the private ucrtbase could be allocated (unwind data is "
               "ucrtbase-relative)";
    }
    auto* const code = static_cast<std::uint8_t*>(block);
    std::memset(code, 0xCC, kInitLoopsBlockSize);
    const std::size_t n0 = emit_loop(code, false);
    const std::size_t n1 = emit_loop(code + kLoopE, true);
    const std::uint8_t unwind[12] = {0x01u, 0x06u, 0x03u, 0x00u, 0x06u, 0x42u, 0x02u, 0x60u, 0x01u, 0x30u, 0x00u, 0x00u};
    std::memcpy(code + kUnwind, unwind, sizeof(unwind));
    const auto rva = static_cast<DWORD>(reinterpret_cast<std::uintptr_t>(block) - ucrt->base);
    auto* const table = reinterpret_cast<RUNTIME_FUNCTION*>(code + kTable);
    table[0] = RUNTIME_FUNCTION{rva, rva + static_cast<DWORD>(n0), rva + static_cast<DWORD>(kUnwind)};
    table[1] = RUNTIME_FUNCTION{rva + static_cast<DWORD>(kLoopE), rva + static_cast<DWORD>(kLoopE + n1),
                                rva + static_cast<DWORD>(kUnwind)};
    DWORD old = 0u;
    if (n0 > kLoopE || kLoopE + n1 > kUnwind) {
        (void)::VirtualFree(block, 0u, MEM_RELEASE);
        return "the generated code does not fit its slots";
    }
    if (::VirtualProtect(block, kInitLoopsBlockSize, PAGE_EXECUTE_READ, &old) == FALSE) {
        (void)::VirtualFree(block, 0u, MEM_RELEASE);
        return "the page could not be made execute-read (VirtualProtect failed)";
    }
    (void)::FlushInstructionCache(::GetCurrentProcess(), block, kInitLoopsBlockSize);
    if (RtlAddFunctionTable(table, 2u, static_cast<DWORD64>(ucrt->base)) == FALSE) {
        (void)::VirtualFree(block, 0u, MEM_RELEASE);
        return "RtlAddFunctionTable failed";
    }
    st.init_loops = reinterpret_cast<std::uintptr_t>(block);
    st.init_loops_owner = ucrt->base;
    st.init_loops_table = reinterpret_cast<std::uintptr_t>(table);
    return nullptr;
}

void release_initializer_loops(PrivateRuntimeState& st) noexcept {
    if (st.init_loops == 0u) {
        return;
    }
    (void)RtlDeleteFunctionTable(reinterpret_cast<PRUNTIME_FUNCTION>(st.init_loops_table));
    (void)::VirtualFree(reinterpret_cast<void*>(st.init_loops), 0u, MEM_RELEASE);
    st.init_loops = 0u;
    st.init_loops_owner = 0u;
    st.init_loops_table = 0u;
}

// Binds the EXE's own _initterm / _initterm_e imports (eager imports, under each runtime DLL name the
// EXE imports them by: an api-ms-win-crt-* set or ucrtbase.dll) to the counting loops. Called after
// every private module was mapped and bound, so none of them binds to the loops; the exact registry
// entries take precedence over the api-ms-win-crt resolver while the EXE is resolved and mapped, and
// private_runtime_exe_mapped binds them back afterwards. An import that does not resolve is left
// alone (it is Rejected when the EXE's imports are resolved, as any other).
bool bind_exe_initializer_counters(GuestRuntime& rt, PrivateRuntimeState& st, exec::HostImportRegistry& reg,
                                   const exec::ParsedPeImage& exe, PrivateLoadFailure& failure) {
    constexpr std::string_view kNames[] = {"_initterm", "_initterm_e"};
    std::uintptr_t thunks[] = {fp(&pg_initterm), fp(&pg_initterm_e)};
    bool placed = false;
    for (const auto& im : exe.imports) {
        if (runtime_target(im.module_name) != "ucrtbase") {
            continue;
        }
        for (const auto& s : im.symbols) {
            for (std::size_t i = 0; i < std::size(kNames); ++i) {
                if (s.by_ordinal || s.name != kNames[i]) {
                    continue;
                }
                const auto real = reg.resolve(im.module_name, s.name);
                if (!real.has_value()) {
                    continue;
                }
                if (!placed) {
                    placed = true;
                    if (const char* const why = make_initializer_loops(st); why == nullptr) {
                        thunks[0] = st.init_loops;
                        thunks[1] = st.init_loops + kLoopE;
                    } else {
                        // The fallback is never silent: a run whose address-to-module answers about _initterm /
                        // _initterm_e name the host DLL says so (debug log and inventory).
                        st.init_loops_fallback = why;
                        rt.append_debug_log(std::string{"gate G3: the initializer loops could not be placed as code "
                                                        "of the private ucrtbase ("} +
                                            why +
                                            "); the EXE's _initterm / _initterm_e are bound to host code: "
                                            "GetModuleHandleEx(FROM_ADDRESS), RtlPcToFileHeader, VirtualQuery and "
                                            "RtlLookupFunctionEntry name the host DLL for them, not ucrtbase");
                    }
                }
                if (!reg.register_symbol(im.module_name, s.name, core::HostVirtAddr{thunks[i]}).has_value()) {
                    failure = {im.module_name, s.name, "register_symbol failed"};
                    return false;
                }
                st.exe_only_bindings.push_back(PrivateRuntimeState::ExeOnlyBinding{
                    im.module_name, s.name, static_cast<std::uintptr_t>(real->value())});
                rt.record_import(kProviderGateG3, im.module_name, s.name, 0u, false, ImportDisposition::Interposed,
                                 thunks[i], kGateG3Reason);
            }
        }
    }
    return true;
}

}  // namespace

void private_runtime_exe_mapped(PrivateRuntimeState& st, exec::HostImportRegistry& reg) noexcept {
    try {
        for (const auto& b : st.exe_only_bindings) {
            (void)reg.register_symbol(b.module, b.symbol, core::HostVirtAddr{b.real});
        }
    } catch (...) {
    }
}

void private_runtime_inventory_exe(GuestRuntime& rt, PrivateRuntimeState& st, exec::HostImportRegistry& reg,
                                   std::span<const std::byte> exe_bytes, std::string_view importer) noexcept {
    try {
        if (!st.collect_inventory) {
            return;
        }
        auto parsed = exec::parse_pe_image(exe_bytes);
        if (parsed.has_value()) {
            inventory_imports(rt, st, reg, *parsed, importer);
        }
    } catch (...) {
    }
}

// ---- MappedFile --------------------------------------------------------------------------------------------------------

MappedFile::~MappedFile() {
    if (view_ != nullptr) {
        (void)::UnmapViewOfFile(view_);
    }
}

MappedFile::MappedFile(MappedFile&& o) noexcept
    : view_(std::exchange(o.view_, nullptr)), size_(std::exchange(o.size_, 0u)) {}

MappedFile& MappedFile::operator=(MappedFile&& o) noexcept {
    if (this != &o) {
        if (view_ != nullptr) {
            (void)::UnmapViewOfFile(view_);
        }
        view_ = std::exchange(o.view_, nullptr);
        size_ = std::exchange(o.size_, 0u);
    }
    return *this;
}

bool MappedFile::open(const std::filesystem::path& path) noexcept {
    const HANDLE f = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        return false;
    }
    LARGE_INTEGER size{};
    void* view = nullptr;
    if (::GetFileSizeEx(f, &size) != FALSE && size.QuadPart > 0 &&
        static_cast<std::uint64_t>(size.QuadPart) <= std::numeric_limits<std::size_t>::max()) {
        if (const HANDLE m = ::CreateFileMappingW(f, nullptr, PAGE_READONLY, 0u, 0u, nullptr); m != nullptr) {
            view = ::MapViewOfFile(m, FILE_MAP_READ, 0u, 0u, 0u);
            (void)::CloseHandle(m);  // the view keeps the section alive
        }
    }
    (void)::CloseHandle(f);
    if (view == nullptr) {
        return false;
    }
    if (view_ != nullptr) {
        (void)::UnmapViewOfFile(view_);
    }
    view_ = view;
    size_ = static_cast<std::size_t>(size.QuadPart);
    return true;
}

// ---- Public (detail) entry points --------------------------------------------------------------------------------------

const PrivateModule* private_module_for(const GuestRuntime& rt, const void* p) noexcept {
    if (rt.priv == nullptr) {
        return nullptr;
    }
    const auto a = reinterpret_cast<std::uintptr_t>(p);
    for (const auto& m : rt.priv->modules) {
        if (m.base != 0u && a >= m.base && a - m.base < m.size) {
            return &m;
        }
    }
    return nullptr;
}

const PrivateModule* initializer_loops_owner(const GuestRuntime& rt, const void* p) noexcept {
    const PrivateRuntimeState* const st = rt.priv;
    if (st == nullptr || st->init_loops == 0u) {
        return nullptr;
    }
    const auto a = reinterpret_cast<std::uintptr_t>(p);
    if (a < st->init_loops || a - st->init_loops >= kInitLoopsBlockSize) {
        return nullptr;
    }
    for (const auto& m : st->modules) {
        if (m.base == st->init_loops_owner) {
            return &m;
        }
    }
    return nullptr;
}

bool private_module_named(const PrivateRuntimeState& st, std::string_view dll) noexcept {
    try {
        return by_norm_name(st, normalize_dll_name(dll)) != nullptr;
    } catch (...) {
        return false;
    }
}

std::uint32_t private_on_thread_init(GuestRuntime& rt, bool is_main) noexcept {
    PrivateRuntimeState* const st = rt.priv;
    if (st == nullptr || !entry_points_allowed(rt)) {
        return 0u;
    }
    if (is_main) {
        // Native order: the loader runs DLL_PROCESS_ATTACH (lpReserved != NULL: static load) of the
        // static dependencies, dependencies first, on the initial thread, before the EXE's TLS
        // callbacks (which the kernel runs right after this hook) and its entry point. A DllMain
        // that fails ends the process before any of the EXE's code runs (STATUS_DLL_INIT_FAILED;
        // a DllMain that raises ends it with that exception's code).
        for (auto& m : st->modules) {
            if (m.entry == 0u) {
                m.process_attached = true;
                continue;
            }
            DllCall c{m.entry, m.base, DLL_PROCESS_ATTACH, reinterpret_cast<void*>(1), FALSE, 0u, 0};
            if (anchored_dllmain(&c)) {
                return 0u;  // the DllMain ended the thread (an exit path): the kernel ends it
            }
            const int faulted = c.faulted;
            if (faulted != 0 || c.result == FALSE) {
                const std::uint32_t status = faulted != 0 ? c.code : kStatusDllInitFailed;
                st->init_failure.store(status, std::memory_order_release);
                char line[96];
                (void)std::snprintf(line, sizeof(line), "DllMain(DLL_PROCESS_ATTACH) %s (0x%08lX)",
                                    faulted != 0 ? "raised an exception" : "returned FALSE",
                                    static_cast<unsigned long>(status));
                rt.record_refusal(m.file_name, "DllMain", line);
                return status;
            }
            m.process_attached = true;
        }
        return 0u;
    }
    // Every other guest thread gets DLL_THREAD_ATTACH, in initialization order, before the EXE's
    // static-TLS callbacks and its entry point (every guest thread leases the EXE, whatever module
    // its entry lies in).
    st->thread_attaches.fetch_add(1u, std::memory_order_relaxed);
    for (auto& m : st->modules) {
        if (m.process_attached && m.thread_calls && m.entry != 0u) {
            DllCall c{m.entry, m.base, DLL_THREAD_ATTACH, nullptr, FALSE, 0u, 0};
            if (anchored_dllmain(&c)) {
                return 0u;  // the DllMain ended the thread: the kernel ends it
            }
        }
    }
    return 0u;
}

void private_on_thread_detach(GuestRuntime& rt) noexcept {
    // The hook calls this only for a thread that receives DLL_THREAD_DETACH (hook_tls_exit): never
    // after a fatal end, never on a thread killed by the process exit.
    // X4: the caller armed the guest-callback anchor; nothing runs once a callback of this exit phase ended
    // the thread (natively it is dead there).
    PrivateRuntimeState* const st = rt.priv;
    if (st == nullptr || !entry_points_allowed(rt) || exec::guest_callback_ended()) {
        return;
    }
    st->thread_detaches.fetch_add(1u, std::memory_order_relaxed);
    for (auto it = st->modules.rbegin(); it != st->modules.rend(); ++it) {
        if (it->process_attached && it->thread_calls && it->entry != 0u) {
            DllCall c{it->entry, it->base, DLL_THREAD_DETACH, nullptr, FALSE, 0u, 0};
            if (anchored_dllmain(&c)) {
                return;
            }
        }
    }
}

void private_on_process_exit(GuestRuntime& rt) noexcept {
    // Natively ExitProcess (also reached when the main thread returns from the entry point) first
    // terminates every other thread, then delivers DLL_PROCESS_DETACH (lpReserved != NULL: process
    // terminating) on the exiting thread. Here the other guest threads were signalled by the exit
    // path and end at their next cancellation point: wait a bounded time for them; if one is still
    // running, DLL_PROCESS_DETACH is skipped (as if the process were terminated) because a running
    // thread may be inside the private runtime.
    PrivateRuntimeState* const st = rt.priv;
    if (st == nullptr) {
        return;
    }
    // An entry point that returned without exit() (no C runtime startup) reaches here without any
    // exit path having signalled the exit begin: do it before the modules' DLL_PROCESS_DETACH.
    rt.notify_exit_begin();
    if (!entry_points_allowed(rt)) {
        return;
    }
    // Bounded well below the drain timeout: a thread that never reaches a cancellation point (pure
    // compute loop) must not also strand the exiting thread. The calling thread is still counted.
    const ULONGLONG deadline = ::GetTickCount64() + 250u;
    while (rt.threads != nullptr && rt.threads->active_thread_count() > 1u && ::GetTickCount64() < deadline) {
        ::Sleep(1);
    }
    if (rt.threads != nullptr && rt.threads->active_thread_count() > 1u) {
        st->detach_skipped.store(true, std::memory_order_relaxed);
        return;
    }
    if (!entry_points_allowed(rt)) {
        return;  // a fault on another thread ended the guest while this one waited
    }
    private_process_detach(rt);
}

bool private_runtime_prepare(GuestRuntime& rt, PrivateRuntimeState& st, exec::HostImportRegistry& reg,
                             exec::ModuleLoader& loader, std::span<const std::byte> exe_bytes,
                             const std::filesystem::path& exe_dir, PrivateLoadFailure& failure) noexcept {
    try {
        // ---- Guest heap and guest-owned standard handles -------------------------------------------
        st.heap = ::HeapCreate(0u, 0u, 0u);
        if (st.heap == nullptr) {
            failure = {"", "", "HeapCreate failed for the guest heap"};
            return false;
        }
        const HANDLE self = ::GetCurrentProcess();
        const DWORD std_ids[3] = {STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE};
        for (int i = 0; i < 3; ++i) {
            const HANDLE h = ::GetStdHandle(std_ids[i]);
            HANDLE dup = nullptr;
            if (h != nullptr && h != INVALID_HANDLE_VALUE &&
                ::DuplicateHandle(self, h, self, &dup, 0u, FALSE, DUPLICATE_SAME_ACCESS) != FALSE) {
                st.std_handles[i] = dup;
                st.owned_handles.insert(dup);
            } else {
                st.std_handles[i] = nullptr;
            }
        }

        // ---- Overrides (registered after pz_kernel32 / win32_shim, which they replace) ----------------
        auto prev = [&](std::string_view n) -> std::uintptr_t {
            const auto r = reg.resolve("KERNEL32.dll", n);
            return r.has_value() ? static_cast<std::uintptr_t>(r->value()) : 0u;
        };
        for (std::size_t i = 0; i < st.prev_bindings.size(); ++i) {
            st.prev_bindings[i] = prev(kPrevNames[i]);
        }
        for (const auto& o : overrides()) {
            for (const std::string_view mod : {std::string_view{"KERNEL32.dll"}, std::string_view{"KERNELBASE.dll"}}) {
                if (!reg.register_symbol(mod, o.name, core::HostVirtAddr{o.fn}).has_value()) {
                    failure = {std::string{mod}, std::string{o.name}, "register_symbol failed"};
                    return false;
                }
                rt.record_import(kProviderPrivate, mod, o.name, 0u, false, ImportDisposition::Interposed, o.fn);
            }
            st.override_names.emplace(o.fn, std::string{o.name});
        }
        if (!reg.register_symbol("ntdll.dll", "RtlPcToFileHeader", core::HostVirtAddr{fp(&p_RtlPcToFileHeader)}).has_value()) {
            failure = {"ntdll.dll", "RtlPcToFileHeader", "register_symbol failed"};
            return false;
        }
        rt.record_import(kProviderPrivate, "ntdll.dll", "RtlPcToFileHeader", 0u, false, ImportDisposition::Interposed,
                         fp(&p_RtlPcToFileHeader));
        // R2: explicit dispositions for everything outside pz_kernel32's policy (no blanket fallback).
        if (!install_private_import_policy(rt, reg)) {
            failure = {"", "", "install_private_import_policy failed"};
            return false;
        }
        GuestRuntime* const prt = &rt;
        auto st_ok = reg.register_module_resolver(
            "api-ms-win-crt-", exec::ModuleResolverMatch::NamePrefix,
            [prt](const exec::ModuleImportRequest& req) -> core::Result<core::HostVirtAddr> {
                if (req.by_ordinal) {
                    return std::unexpected(core::Error::make(core::ErrorCategory::UnsupportedFeature, "ordinal"));
                }
                auto r = prt->registry->resolve("ucrtbase.dll", req.symbol_name);
                prt->record_import(kProviderPrivate, req.module_name, req.symbol_name, 0u, false,
                                   r.has_value() ? ImportDisposition::Interposed : ImportDisposition::Rejected,
                                   r.has_value() ? static_cast<std::uintptr_t>(r->value()) : 0u);
                return r;
            });
        if (!st_ok.has_value()) {
            failure = {"api-ms-win-crt-", "", "register_module_resolver failed"};
            return false;
        }

        // ---- Runtime closure of the EXE (app-local first, then System32) -----------------------------
        auto exe = exec::parse_pe_image(exe_bytes);
        if (!exe.has_value()) {
            failure = {"", "", "cannot parse the guest EXE"};
            return false;
        }
        std::map<std::string, PrivateModule> found;
        std::vector<std::string> work;
        auto want = [&](std::string_view dll) {
            const std::string t = runtime_target(dll);
            if (!t.empty() && !found.contains(t) && std::find(work.begin(), work.end(), t) == work.end()) {
                work.push_back(t);
            }
        };
        for (const auto& m : exe->imports) {
            want(m.module_name);
        }
        for (const auto& m : exe->delay_imports) {
            want(m.module_name);
        }
        const std::filesystem::path sys = system_dir();
        while (!work.empty()) {
            const std::string name = work.back();
            work.pop_back();
            PrivateModule pm{};
            pm.name = name;
            pm.file_name = name + ".dll";
            std::error_code ec;
            const std::filesystem::path local = exe_dir / pm.file_name;
            if (std::filesystem::is_regular_file(local, ec)) {
                pm.origin = "app-local";
                if (!pm.file.open(local)) {
                    failure = {pm.file_name, "", "cannot read app-local copy"};
                    return false;
                }
            } else {
                pm.origin = "system32";
                if (!pm.file.open(sys / pm.file_name)) {
                    failure = {pm.file_name, "", "runtime DLL not found in the guest directory or System32"};
                    return false;
                }
            }
            auto parsed = exec::parse_pe_image(pm.file.bytes());
            if (!parsed.has_value()) {
                failure = {pm.file_name, "", "cannot parse runtime DLL: " + std::string{parsed.error().message}};
                return false;
            }
            for (const auto& im : parsed->imports) {
                const std::string t = runtime_target(im.module_name);
                if (!t.empty() && t != name && std::find(pm.deps.begin(), pm.deps.end(), t) == pm.deps.end()) {
                    pm.deps.push_back(t);
                    want(t);
                }
            }
            pm.guest_path = rt.guest_root + std::wstring(pm.file_name.begin(), pm.file_name.end());
            found.emplace(name, std::move(pm));
        }
        // Dependencies first (depth-first post-order, deterministic by name).
        std::vector<std::string> order;
        std::set<std::string> visiting;
        std::function<void(const std::string&)> visit = [&](const std::string& n) {
            if (std::find(order.begin(), order.end(), n) != order.end() || visiting.contains(n)) {
                return;
            }
            visiting.insert(n);
            for (const auto& d : found.at(n).deps) {
                visit(d);
            }
            order.push_back(n);
        };
        for (const auto& [n, m] : found) {
            visit(n);
        }

        // ---- Map, bind and register each module -------------------------------------------------------
        exec::ModuleLoadOptions opt{};
        opt.allow_delay_imports = true;
        opt.allow_forwarded_exports = true;
        opt.allow_ordinal_imports = true;
        opt.allow_static_tls = true;
        for (const auto& n : order) {
            st.modules.push_back(std::move(found.at(n)));
            PrivateModule& m = st.modules.back();
            st.loading = m.file_name;
            {
                std::lock_guard lock{rt.mutex};
                rt.rejected_imports.clear();
            }
            auto h = loader.load_module(m.file.bytes(), reg, opt);
            if (!h.has_value()) {
                std::string mod;
                std::string sym;
                {
                    std::lock_guard lock{rt.mutex};
                    if (!rt.rejected_imports.empty()) {
                        mod = rt.rejected_imports.front().first;
                        sym = rt.rejected_imports.front().second;
                    }
                }
                failure = {m.file_name + " -> " + mod, sym, "ModuleLoader::load_module failed: " + std::string{h.error().message}};
                st.loading.clear();
                st.modules.pop_back();
                return false;
            }
            m.handle = *h;
            const auto info = loader.query_module(m.handle);
            if (!info.has_value()) {
                failure = {m.file_name, "", "query_module failed"};
                st.loading.clear();
                return false;
            }
            m.base = static_cast<std::uintptr_t>(info->actual_host_base.value());
            m.size = info->mapped_size.value();
            m.entry = static_cast<std::uintptr_t>(info->entry_point.value());
            st.private_bytes_mapped += m.size;
            // Inventory of this module's static imports (resolved again; resolution is idempotent).
            auto parsed = exec::parse_pe_image(m.file.bytes());
            if (parsed.has_value() && st.collect_inventory) {
                inventory_imports(rt, st, reg, *parsed, m.file_name);
            }
            st.loading.clear();
            if (!bind_module_exports(reg, loader, m)) {
                failure = {m.file_name, "", "export registration failed"};
                return false;
            }
            if (m.name == "ucrtbase" && !interpose_exit_family(rt, st, reg, m.file_name, failure)) {
                return false;
            }
            // The module's exports are not entered in the import ledger here (thousands per guest
            // process): an EXE import bound to one is recorded when the EXE's imports are resolved
            // (attributed to this provider by address, private_module_for).
        }
        // ---- Gate G3 instrumentation (the EXE's own initializer-table calls only) -------------------
        if (!bind_exe_initializer_counters(rt, st, reg, *exe, failure)) {
            return false;
        }
        return true;
    } catch (...) {
        st.loading.clear();
        failure = {"", "", "out of memory preparing the private runtime"};
        return false;
    }
}

namespace {

// Acquires `m` within `wait_ms` (a stranded guest thread may hold it: never wait unbounded).
[[nodiscard]] bool lock_bounded(std::mutex& m, std::uint32_t wait_ms) noexcept {
    const ULONGLONG deadline = ::GetTickCount64() + wait_ms;
    for (;;) {
        if (m.try_lock()) {
            return true;
        }
        if (::GetTickCount64() >= deadline) {
            return false;
        }
        ::Sleep(1);
    }
}

// Removes the guest's console control handlers from the host process (st.mutex held).
void remove_ctrl_handlers_locked(PrivateRuntimeState& st) noexcept {
    for (void* h : st.ctrl_handlers) {
        (void)::SetConsoleCtrlHandler(reinterpret_cast<PHANDLER_ROUTINE>(h), FALSE);
    }
    st.ctrl_handlers.clear();
}

}  // namespace

bool private_runtime_quarantine(PrivateRuntimeState& st, std::uint32_t wait_ms) noexcept {
    if (!lock_bounded(st.mutex, wait_ms)) {
        return false;
    }
    std::lock_guard lock{st.mutex, std::adopt_lock};
    remove_ctrl_handlers_locked(st);
    st.quarantined.store(true, std::memory_order_release);
    return true;
}

void private_runtime_write_inventory(PrivateRuntimeState& st, const std::filesystem::path& path,
                                     std::size_t stranded_threads) noexcept {
    try {
        // Run-time lookups may still be appended by a stranded thread of a quarantined guest: copy
        // them under the lock (bounded), everything else was fixed at load.
        std::vector<InventoryRow> dynamic;
        bool dynamic_complete = false;
        if (lock_bounded(st.mutex, 2000u)) {
            std::lock_guard lock{st.mutex, std::adopt_lock};
            dynamic = st.dynamic;
            dynamic_complete = true;
        }
        std::ofstream o(path, std::ios::binary | std::ios::trunc);
        o << "# section\timporter\tmodule\tsymbol\tresolution\r\n";
        for (const auto& m : st.modules) {
            o << "module\t" << m.file_name << "\t" << m.origin << "\t" << m.size << "\t"
              << (m.entry != 0u ? "has-entry" : "no-entry") << "\r\n";
        }
        for (const auto& r : st.inventory) {
            o << "static\t" << r.importer << "\t" << r.module << "\t" << r.symbol << "\t" << r.resolution << "\r\n";
        }
        for (const auto& r : dynamic) {
            o << "dynamic\t" << r.importer << "\t" << r.module << "\t" << r.symbol << "\t" << r.resolution << "\r\n";
        }
        if (!dynamic_complete) {
            o << "dynamic\t-\t-\t-\tnot written: a stranded guest thread held the runtime state lock\r\n";
        }
        o << "lifecycle\tthread_attach\t" << st.thread_attaches.load(std::memory_order_relaxed) << "\r\n";
        o << "lifecycle\tthread_detach\t" << st.thread_detaches.load(std::memory_order_relaxed) << "\r\n";
        o << "lifecycle\tprocess_detach\t"
          << (st.process_detached.load(std::memory_order_relaxed)
                  ? "delivered"
                  : (st.detach_skipped.load(std::memory_order_relaxed) ? "skipped" : "not-reached"))
          << "\r\n";
        if (const std::uint32_t c = st.fastfail_condition.load(std::memory_order_acquire); c != 0u) {
            const char* const via = st.fastfail_via.load(std::memory_order_acquire);
            char code[16];
            (void)std::snprintf(code, sizeof(code), "0x%08X", static_cast<unsigned>(c));
            o << "fastfail\t" << (via != nullptr ? via : "?") << "\tcondition\t" << code
              << "\tended as 0xC0000409 (AbortOrTerminate)\r\n";
        }
        if (st.init_loops_fallback != nullptr) {
            o << "gate-g3\tinitializer-loops\thost-code\t" << st.init_loops_fallback << "\r\n";
        }
        if (stranded_threads != 0u) {
            o << "quarantine\tstranded\t" << stranded_threads
              << "\thost quarantined: guest memory kept mapped, nothing reset; console control handlers "
              << (st.quarantined.load(std::memory_order_acquire) ? "removed" : "NOT removed (lock held)") << "\r\n";
        }
    } catch (...) {
    }
}

void private_runtime_teardown(GuestRuntime& rt, PrivateRuntimeState& st, bool unload) noexcept {
    {
        std::lock_guard lock{st.mutex};
        remove_ctrl_handlers_locked(st);
    }
    if (!unload) {
        return;  // stranded guest threads may still execute inside the private modules
    }
    std::vector<PzTpWork*> works;
    {
        std::lock_guard lock{st.mutex};
        works.assign(st.tp_works.begin(), st.tp_works.end());
        st.tp_works.clear();
    }
    for (PzTpWork* w : works) {
        if (w->idle != nullptr) {
            (void)::CloseHandle(w->idle);
        }
        delete w;
    }
    release_initializer_loops(st);
    if (rt.loader != nullptr) {
        for (auto it = st.modules.rbegin(); it != st.modules.rend(); ++it) {
            if (it->handle.is_valid()) {
                (void)rt.loader->unload_module(it->handle);
                it->handle = exec::ModuleHandle{};
            }
        }
    }
    if (st.heap != nullptr) {
        (void)::HeapDestroy(st.heap);
        st.heap = nullptr;
        std::lock_guard lock{st.heap_mutex};
        st.live_blocks.clear();
    }
    {
        std::lock_guard lock{st.mutex};
        for (void* h : st.owned_handles) {
            (void)::CloseHandle(h);
        }
        st.owned_handles.clear();
        st.writable_handles.clear();  // a subset of owned_handles: closed above
    }
    // FLS values the embedder thread may hold for this guest (e.g. from EXE TLS callbacks run on it).
    std::memset(thread_fls_values(), 0, kMaxFlsSlots * sizeof(void*));
    st.prev_bindings = {};
}

}  // namespace pz::abi::detail
