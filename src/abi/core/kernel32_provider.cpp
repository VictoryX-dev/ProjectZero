// SPDX-License-Identifier: GPL-3.0-or-later
#include "kernel32_provider.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_set>

#include "guest_memory_observation.hpp"
#include "guest_runtime.hpp"
#include "private_internal.hpp"
#include "pz/abi/guest_process.hpp"
#include "pz/core/compatibility_diagnostics.hpp"
#include "pz/exec/win32_shim_internal.hpp"
#include "pz/kernel/handle_table.hpp"
#include "pz/kernel/kernel_object.hpp"

namespace pz::abi::detail {

GuestRuntime* runtime_from_context(const AbiProviderContext& ctx) noexcept {
    auto* const gp = dynamic_cast<GuestProcess*>(ctx.process);
    return (gp != nullptr) ? gp->runtime_internal() : nullptr;
}

namespace {

// Shim thunks replaced by this provider; non-guest-process handles are still routed to them.
struct PreviousShimThunks {
    BOOL(WINAPI* close_handle)(HANDLE) = nullptr;
    DWORD(WINAPI* wait_single)(HANDLE, DWORD) = nullptr;
    BOOL(WINAPI* read_file)(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED) = nullptr;
    BOOL(WINAPI* write_file)(HANDLE, LPCVOID, DWORD, LPDWORD, LPOVERLAPPED) = nullptr;
};
PreviousShimThunks g_prev{};

constexpr DWORD kStillActive = 259u;  // STILL_ACTIVE

void set_error(DWORD e) noexcept {
    exec::shim_internal::set_guest_last_error(e);
    ::SetLastError(e);
}

[[nodiscard]] bool is_host_std_handle(HANDLE h) noexcept {
    if (h == nullptr || h == INVALID_HANDLE_VALUE) {
        return false;
    }
    return h == GetStdHandle(STD_INPUT_HANDLE) || h == GetStdHandle(STD_OUTPUT_HANDLE) ||
           h == GetStdHandle(STD_ERROR_HANDLE);
}

[[nodiscard]] std::optional<IssuedHandle> find_issued(GuestRuntime& rt, HANDLE h) noexcept {
    std::lock_guard lock{rt.handles_mutex};
    const auto it = rt.issued_handles.find(h);
    if (it == rt.issued_handles.end()) {
        return std::nullopt;
    }
    return it->second;
}

// Enters a real handle issued to the guest by `function`. False when the table is full (V3A-23: a recorded
// refusal naming the function) or out of memory; the caller closes the handle and fails with
// ERROR_NOT_ENOUGH_MEMORY.
[[nodiscard]] bool track_issued(GuestRuntime& rt, HANDLE h, IssuedKind kind, std::string_view function) noexcept {
    std::size_t held = 0u;
    try {
        std::lock_guard lock{rt.handles_mutex};
        if (rt.issued_handles.size() < rt.issued_handle_limit) {
            rt.issued_handles.emplace(h, IssuedHandle{.kind = kind});
            return true;
        }
        held = rt.issued_handles.size();
    } catch (...) {
        return false;
    }
    try {
        rt.record_refusal(function, "handle limit reached - the guest holds " + std::to_string(held) +
                                        " issued handles it has not closed (issued-handle table capacity)");
    } catch (...) {
    }
    return false;
}

[[nodiscard]] bool untrack_issued(GuestRuntime& rt, HANDLE h, IssuedHandle* out) noexcept {
    std::lock_guard lock{rt.handles_mutex};
    const auto it = rt.issued_handles.find(h);
    if (it == rt.issued_handles.end()) {
        return false;
    }
    if (out != nullptr) {
        *out = it->second;
    }
    rt.issued_handles.erase(it);
    return true;
}

// Host object a guest handle refers to for waiting purposes, or nullptr.
[[nodiscard]] HANDLE translate_waitable(GuestRuntime* rt, HANDLE h) noexcept {
    if (rt == nullptr) {
        return nullptr;
    }
    if (const auto issued = find_issued(*rt, h); issued.has_value()) {
        return (issued->kind == IssuedKind::FindFile) ? nullptr : h;
    }
    if (rt->shim != nullptr) {
        if (void* const ev = exec::shim_internal::host_event_for(*rt->shim, h); ev != nullptr) {
            return static_cast<HANDLE>(ev);
        }
    }
    if (rt->priv != nullptr) {
        // R2: private mode - real handles the guest owns and its own pseudo handles are waitable too.
        const priv::GuestHandleKind k = priv::classify_guest_handle(h);
        if (k == priv::GuestHandleKind::Owned || k == priv::GuestHandleKind::PseudoProcess ||
            k == priv::GuestHandleKind::PseudoThread) {
            return h;
        }
    }
    return nullptr;
}

// ERROR_INVALID_HANDLE for a handle the function does not accept; in private mode a value the guest
// was never issued is also recorded as a refusal (R2 handle provenance).
void invalid_handle(GuestRuntime* rt, std::string_view function, HANDLE h) noexcept {
    if (rt != nullptr && rt->priv != nullptr && priv::classify_guest_handle(h) == priv::GuestHandleKind::Foreign) {
        priv::refuse_foreign_handle(function, h);
        return;
    }
    set_error(ERROR_INVALID_HANDLE);
}

template <typename Ch>
DWORD copy_out(std::basic_string_view<Ch> s, Ch* buf, DWORD size) noexcept {
    if (buf == nullptr || size == 0u) {
        set_error(ERROR_INSUFFICIENT_BUFFER);
        return 0u;
    }
    if (s.size() < size) {
        std::memcpy(buf, s.data(), s.size() * sizeof(Ch));
        buf[s.size()] = Ch{0};
        set_error(ERROR_SUCCESS);
        return static_cast<DWORD>(s.size());
    }
    std::memcpy(buf, s.data(), (static_cast<std::size_t>(size) - 1u) * sizeof(Ch));
    buf[size - 1u] = Ch{0};
    set_error(ERROR_INSUFFICIENT_BUFFER);
    return size;
}

[[nodiscard]] std::wstring leaf_name(std::wstring_view p) {
    const std::size_t pos = p.find_last_of(L"\\/");
    return std::wstring{(pos == std::wstring_view::npos) ? p : p.substr(pos + 1u)};
}

[[nodiscard]] bool wiequals(std::wstring_view a, std::wstring_view b) noexcept {
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](wchar_t x, wchar_t y) {
               const auto lx = (x >= L'A' && x <= L'Z') ? static_cast<wchar_t>(x - L'A' + L'a') : x;
               const auto ly = (y >= L'A' && y <= L'Z') ? static_cast<wchar_t>(y - L'A' + L'a') : y;
               return lx == ly;
           });
}

[[nodiscard]] bool names_guest_exe(GuestRuntime& rt, std::wstring_view leaf) noexcept {
    if (wiequals(leaf, rt.exe_name)) {
        return true;
    }
    const std::wstring_view exe{rt.exe_name};
    return exe.size() > 4u && wiequals(leaf, exe.substr(0, exe.size() - 4u));
}

// ---- Module identity ---------------------------------------------------------------------------------

HMODULE module_handle_for_name(GuestRuntime& rt, LPCWSTR name, bool load) noexcept {
    if (name == nullptr) {
        return reinterpret_cast<HMODULE>(rt.image_base);
    }
    try {
        const std::wstring leaf = leaf_name(name);
        if (names_guest_exe(rt, leaf)) {
            return reinterpret_cast<HMODULE>(rt.image_base);
        }
        const std::string n = narrow_acp(leaf);
        const std::string norm = normalize_dll_name(n);
        // Console runtime modules (ADR-063): no host DLL exists; the module is the provider's entry
        // points, reached through the runtime's handle for it. A console title's linked runtime stub
        // loads xgameruntime.dll this way and looks its entry points up with GetProcAddress.
        if (std::wstring_view{name}.find_first_of(L"\\/") == std::wstring_view::npos && is_provider_only_module(norm) &&
            rt.registry != nullptr && rt.registry->knows_module(n)) {
            if (void* const h = rt.provider_module(norm); h != nullptr) {
                return static_cast<HMODULE>(h);
            }
        }
        if (std::wstring_view{name}.find_first_of(L"\\/") == std::wstring_view::npos &&
            is_allow_listed_host_module(norm) && rt.registry != nullptr && rt.registry->knows_module(n)) {
            if (void* const h = rt.host_module(n, load); h != nullptr) {
                return static_cast<HMODULE>(h);
            }
        }
        if (load) {
            rt.record_refusal("LoadLibrary", "module is neither the guest image nor a bound provider module: " + n);
        }
    } catch (...) {
    }
    set_error(ERROR_MOD_NOT_FOUND);
    return nullptr;
}

HMODULE WINAPI k_GetModuleHandleW(LPCWSTR name) noexcept {
    note_service_call(ServiceKind::Other);
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr) {
        set_error(ERROR_MOD_NOT_FOUND);
        return nullptr;
    }
    return module_handle_for_name(*rt, name, false);
}

HMODULE WINAPI k_GetModuleHandleA(LPCSTR name) noexcept {
    note_service_call(ServiceKind::Other);
    if (name == nullptr) {
        return k_GetModuleHandleW(nullptr);
    }
    try {
        const std::wstring w = widen_acp(name);
        return k_GetModuleHandleW(w.c_str());
    } catch (...) {
        set_error(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
}

BOOL module_handle_ex(DWORD flags, const void* name_or_address, bool wide, HMODULE* out) noexcept {
    if (out == nullptr) {
        set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    *out = nullptr;
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr) {
        set_error(ERROR_MOD_NOT_FOUND);
        return FALSE;
    }
    if ((flags & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS) != 0u) {
        if (const std::uintptr_t base = rt->guest_module_base_for(name_or_address); base != 0u) {
            *out = reinterpret_cast<HMODULE>(base);
            return TRUE;
        }
        PVOID base = nullptr;
        if (RtlPcToFileHeader(const_cast<PVOID>(name_or_address), &base) != nullptr &&
            rt->host_module_name(base).has_value()) {
            *out = static_cast<HMODULE>(base);
            return TRUE;
        }
        set_error(ERROR_MOD_NOT_FOUND);
        return FALSE;
    }
    HMODULE h = nullptr;
    if (wide) {
        h = k_GetModuleHandleW(static_cast<LPCWSTR>(name_or_address));
    } else {
        h = k_GetModuleHandleA(static_cast<LPCSTR>(name_or_address));
    }
    *out = h;
    return h != nullptr ? TRUE : FALSE;
}

BOOL WINAPI k_GetModuleHandleExW(DWORD flags, LPCWSTR name, HMODULE* out) noexcept {
    note_service_call(ServiceKind::Other);
    return module_handle_ex(flags, name, true, out);
}

BOOL WINAPI k_GetModuleHandleExA(DWORD flags, LPCSTR name, HMODULE* out) noexcept {
    note_service_call(ServiceKind::Other);
    return module_handle_ex(flags, name, false, out);
}

DWORD WINAPI k_GetModuleFileNameW(HMODULE h, LPWSTR buf, DWORD size) noexcept {
    note_service_call(ServiceKind::Other);
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr) {
        set_error(ERROR_MOD_NOT_FOUND);
        return 0u;
    }
    if (h == nullptr || reinterpret_cast<std::uintptr_t>(h) == rt->image_base) {
        return copy_out<wchar_t>(rt->exe_guest_path, buf, size);
    }
    if (rt->host_module_name(h).has_value()) {
        // Host directory names are never exposed to the guest (spec 2.2).
        rt->record_refusal("GetModuleFileName", "path of a host runtime module requested");
        set_error(ERROR_ACCESS_DENIED);
        return 0u;
    }
    set_error(ERROR_MOD_NOT_FOUND);
    return 0u;
}

DWORD WINAPI k_GetModuleFileNameA(HMODULE h, LPSTR buf, DWORD size) noexcept {
    note_service_call(ServiceKind::Other);
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr) {
        set_error(ERROR_MOD_NOT_FOUND);
        return 0u;
    }
    if (h == nullptr || reinterpret_cast<std::uintptr_t>(h) == rt->image_base) {
        return copy_out<char>(rt->exe_guest_path_a, buf, size);
    }
    if (rt->host_module_name(h).has_value()) {
        rt->record_refusal("GetModuleFileName", "path of a host runtime module requested");
        set_error(ERROR_ACCESS_DENIED);
        return 0u;
    }
    set_error(ERROR_MOD_NOT_FOUND);
    return 0u;
}

HMODULE WINAPI k_LoadLibraryExW(LPCWSTR name, HANDLE file, DWORD flags) noexcept {
    note_service_call(ServiceKind::Other);
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr || name == nullptr) {
        set_error(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    constexpr DWORD kAllowedFlags = 0x00001F00u | LOAD_WITH_ALTERED_SEARCH_PATH;  // LOAD_LIBRARY_SEARCH_*
    if (file != nullptr || (flags & ~kAllowedFlags) != 0u) {
        rt->record_refusal("LoadLibraryEx", "unsupported flags (data-file / resource / no-resolve loads)");
        set_error(ERROR_NOT_SUPPORTED);
        return nullptr;
    }
    return module_handle_for_name(*rt, name, true);
}

HMODULE WINAPI k_LoadLibraryW(LPCWSTR name) noexcept {
    return k_LoadLibraryExW(name, nullptr, 0u);
}

HMODULE WINAPI k_LoadLibraryExA(LPCSTR name, HANDLE file, DWORD flags) noexcept {
    note_service_call(ServiceKind::Other);
    if (name == nullptr) {
        set_error(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    try {
        const std::wstring w = widen_acp(name);
        return k_LoadLibraryExW(w.c_str(), file, flags);
    } catch (...) {
        set_error(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
}

HMODULE WINAPI k_LoadLibraryA(LPCSTR name) noexcept {
    return k_LoadLibraryExA(name, nullptr, 0u);
}

BOOL WINAPI k_FreeLibrary(HMODULE h) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt != nullptr && h != nullptr &&
        (reinterpret_cast<std::uintptr_t>(h) == rt->image_base || rt->host_module_name(h).has_value())) {
        return TRUE;  // References are owned by the guest process and released at teardown.
    }
    set_error(ERROR_INVALID_HANDLE);
    return FALSE;
}

// Diagnostics subsystem of dynamic-lookup misses; read back by the application gates
// (src/app/app_gate_guest_run.cpp uses the same literal).
constexpr std::string_view kDynamicLookupMissSubsystem = "pz.abi.kernel32.dynamic_lookup_miss";

// WP-G3 (W2B-3): does the real host module `h` (already mapped; the runtime holds a reference)
// export `name` (or the ordinal)? Answered from the module's in-memory export directory only - a
// data read, never GetProcAddress, so no forwarder target is loaded on the guest's say-so.
// nullopt: the export directory could not be read consistently (undecidable).
[[nodiscard]] std::optional<bool> host_module_exports(HMODULE h, LPCSTR name, bool by_ordinal) noexcept {
    const auto* const base = reinterpret_cast<const std::uint8_t*>(h);
    const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) {
        return std::nullopt;
    }
    const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return std::nullopt;
    }
    const std::uint64_t image_size = nt->OptionalHeader.SizeOfImage;
    if (nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_EXPORT) {
        return false;
    }
    const IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (dir.VirtualAddress == 0u || dir.Size == 0u) {
        return false;  // the module exports nothing
    }
    const auto in_image = [image_size](std::uint64_t rva, std::uint64_t bytes) {
        return rva <= image_size && bytes <= image_size - rva;
    };
    if (!in_image(dir.VirtualAddress, sizeof(IMAGE_EXPORT_DIRECTORY))) {
        return std::nullopt;
    }
    const auto* const exp = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
    if (!in_image(exp->AddressOfFunctions, std::uint64_t{exp->NumberOfFunctions} * 4u) ||
        !in_image(exp->AddressOfNames, std::uint64_t{exp->NumberOfNames} * 4u) ||
        !in_image(exp->AddressOfNameOrdinals, std::uint64_t{exp->NumberOfNames} * 2u)) {
        return std::nullopt;
    }
    const auto* const functions = reinterpret_cast<const std::uint32_t*>(base + exp->AddressOfFunctions);
    if (by_ordinal) {
        const auto ordinal = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(name));
        if (ordinal < exp->Base || ordinal - exp->Base >= exp->NumberOfFunctions) {
            return false;
        }
        return functions[ordinal - exp->Base] != 0u;
    }
    const auto* const names = reinterpret_cast<const std::uint32_t*>(base + exp->AddressOfNames);
    const auto* const ordinals = reinterpret_cast<const std::uint16_t*>(base + exp->AddressOfNameOrdinals);
    const std::size_t wanted_len = strnlen(name, 4096u);
    for (std::uint32_t i = 0; i < exp->NumberOfNames; ++i) {
        const std::uint32_t rva = names[i];
        if (!in_image(rva, wanted_len + 1u)) {
            continue;
        }
        const char* const candidate = reinterpret_cast<const char*>(base + rva);
        if (std::memcmp(candidate, name, wanted_len) == 0 && candidate[wanted_len] == '\0') {
            return ordinals[i] < exp->NumberOfFunctions && functions[ordinals[i]] != 0u;
        }
    }
    return false;
}

FARPROC WINAPI k_GetProcAddress(HMODULE h, LPCSTR name) noexcept {
    note_service_call(ServiceKind::Other);
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr || h == nullptr || name == nullptr) {
        set_error(ERROR_INVALID_HANDLE);
        return nullptr;
    }
    const auto raw = reinterpret_cast<std::uintptr_t>(name);
    const bool by_ordinal = raw <= 0xFFFFu;
    try {
        const std::string label = by_ordinal ? "#" + std::to_string(raw) : std::string{name};
        // A lookup that fails here but would fail natively too (the module does not export the
        // name) is an optional-API probe, not a refusal: it is counted for gate G4 evidence
        // (services.dynamic_lookup_misses) through the diagnostics sink.
        const auto note_miss = [&](std::string_view module) {
            ::pz::core::CompatibilityDiagnostics::instance().record(
                ::pz::core::DiagnosticCategory::UnresolvedImportSymbol, ::pz::core::ErrorCategory::None,
                kDynamicLookupMissSubsystem, std::string{module} + "!" + label);
        };
        if (reinterpret_cast<std::uintptr_t>(h) == rt->image_base) {
            auto r = by_ordinal ? rt->loader->resolve_export_by_ordinal(rt->exe_module, static_cast<std::uint16_t>(raw))
                                : rt->loader->resolve_export(rt->exe_module, name);
            if (r.has_value()) {
                return reinterpret_cast<FARPROC>(static_cast<std::uintptr_t>(r->value()));
            }
            note_miss(narrow_acp(rt->exe_name));  // the guest's own image: natively absent too
            set_error(ERROR_PROC_NOT_FOUND);
            return nullptr;
        }
        const auto mod = rt->host_module_name(h);
        if (!mod.has_value()) {
            set_error(ERROR_MOD_NOT_FOUND);
            return nullptr;
        }
        const std::string dll = *mod + ".dll";
        auto r = by_ordinal ? rt->registry->resolve_ordinal(dll, static_cast<std::uint16_t>(raw))
                            : rt->registry->resolve(dll, name);
        if (r.has_value()) {
            return reinterpret_cast<FARPROC>(static_cast<std::uintptr_t>(r->value()));
        }
        if (rt->is_provider_module(h)) {
            // No host image to compare with: what the console module exports is not known here, so
            // every miss is reported. The refusals of a run are the list of what a title still needs.
            rt->record_refusal(dll, "GetProcAddress", label + ": not implemented by the console runtime provider");
            set_error(ERROR_PROC_NOT_FOUND);
            return nullptr;
        }
        // Natively present but not provided: a refusal (G4). Undecidable: treated as a refusal.
        const std::optional<bool> native = host_module_exports(h, name, by_ordinal);
        if (!native.has_value()) {
            rt->record_refusal(dll, "GetProcAddress",
                               label + ": no provider binds it; whether " + dll +
                                   " exports it natively could not be determined, so it is treated as refused");
        } else if (*native) {
            rt->record_refusal(dll, "GetProcAddress",
                               label + ": exported natively by " + dll + " but not provided to guests");
        } else {
            note_miss(dll);
        }
    } catch (...) {
    }
    set_error(ERROR_PROC_NOT_FOUND);
    return nullptr;
}

// ---- Startup state -----------------------------------------------------------------------------------

void WINAPI k_GetStartupInfoW(LPSTARTUPINFOW si) noexcept {
    note_service_call(ServiceKind::Other);
    if (si == nullptr) {
        return;
    }
    std::memset(si, 0, sizeof(*si));
    si->cb = sizeof(*si);
}

void WINAPI k_GetStartupInfoA(LPSTARTUPINFOA si) noexcept {
    note_service_call(ServiceKind::Other);
    if (si == nullptr) {
        return;
    }
    std::memset(si, 0, sizeof(*si));
    si->cb = sizeof(*si);
}

LPWSTR WINAPI k_GetCommandLineW() noexcept {
    note_service_call(ServiceKind::Other);
    GuestRuntime* const rt = current_runtime();
    return (rt != nullptr) ? rt->wcmdln : nullptr;
}

LPSTR WINAPI k_GetCommandLineA() noexcept {
    note_service_call(ServiceKind::Other);
    GuestRuntime* const rt = current_runtime();
    return (rt != nullptr) ? rt->acmdln : nullptr;
}

HANDLE WINAPI k_GetCurrentProcess() noexcept {
    return reinterpret_cast<HANDLE>(static_cast<LONG_PTR>(-1));
}

BOOL WINAPI k_IsDebuggerPresent() noexcept {
    return FALSE;
}

void WINAPI k_OutputDebugStringA(LPCSTR s) noexcept {
    note_service_call(ServiceKind::Other);
    if (GuestRuntime* const rt = current_runtime(); rt != nullptr && s != nullptr) {
        try {
            rt->append_debug_log(std::string{s});
        } catch (...) {
        }
    }
}

void WINAPI k_OutputDebugStringW(LPCWSTR s) noexcept {
    note_service_call(ServiceKind::Other);
    if (GuestRuntime* const rt = current_runtime(); rt != nullptr && s != nullptr) {
        try {
            rt->append_debug_log(narrow_utf8(s));
        } catch (...) {
        }
    }
}

// ---- Exit ------------------------------------------------------------------------------------------------

[[noreturn]] void WINAPI k_ExitProcess(UINT code) noexcept {
    terminate_guest_process(ExitCause::ExitRequested, code, ExitFlavor::Immediate);
}

BOOL WINAPI k_TerminateProcess(HANDLE process, UINT code) noexcept {
    const bool self = process == k_GetCurrentProcess() || GetProcessId(process) == GetCurrentProcessId();
    if (self) {
        // Fatal (W2A-9): natively TerminateProcess runs no FLS, TLS or DLL notification at all.
        terminate_guest_process(ExitCause::AbortOrTerminate, code, ExitFlavor::Abort);
    }
    if (GuestRuntime* const rt = current_runtime(); rt != nullptr) {
        rt->record_refusal("TerminateProcess", "termination of a process other than the guest");
    }
    set_error(ERROR_ACCESS_DENIED);
    return FALSE;
}

[[noreturn]] void WINAPI k_ExitThread(DWORD code) noexcept {
    end_current_guest_thread(code);
}

LPTOP_LEVEL_EXCEPTION_FILTER WINAPI k_SetUnhandledExceptionFilter(LPTOP_LEVEL_EXCEPTION_FILTER f) noexcept {
    note_service_call(ServiceKind::Other);
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr) {
        return nullptr;
    }
    return reinterpret_cast<LPTOP_LEVEL_EXCEPTION_FILTER>(
        rt->unhandled_exception_filter.exchange(reinterpret_cast<void*>(f), std::memory_order_acq_rel));
}

LONG WINAPI k_UnhandledExceptionFilter(EXCEPTION_POINTERS* ep) noexcept {
    GuestRuntime* const rt = current_runtime();
    void* const f = (rt != nullptr) ? rt->unhandled_exception_filter.load(std::memory_order_acquire) : nullptr;
    if (f != nullptr) {
        return reinterpret_cast<LPTOP_LEVEL_EXCEPTION_FILTER>(f)(ep);
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

// ---- Threads --------------------------------------------------------------------------------------------

HANDLE WINAPI k_CreateThread(LPSECURITY_ATTRIBUTES, SIZE_T stack_size, LPTHREAD_START_ROUTINE start, LPVOID param,
                             DWORD flags, LPDWORD tid) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr || start == nullptr) {
        set_error(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    if ((flags & CREATE_SUSPENDED) != 0u && rt->priv != nullptr) {
        // R2: private mode serves ResumeThread / SuspendThread on the guest's own threads (the
        // private runtime's _beginthread creates its threads suspended).
        return priv::create_suspended_guest_thread(*rt, start, param, stack_size,
                                                   (flags & STACK_SIZE_PARAM_IS_A_RESERVATION) != 0u, tid);
    }
    if ((flags & CREATE_SUSPENDED) != 0u) {
        rt->record_refusal("CreateThread", "CREATE_SUSPENDED is not supported for guest threads");
        set_error(ERROR_NOT_SUPPORTED);
        return nullptr;
    }
    // dwStackSize / STACK_SIZE_PARAM_IS_A_RESERVATION are honoured (ADR-061 item 6).
    auto created = create_guest_thread(*rt, reinterpret_cast<std::uintptr_t>(start),
                                       reinterpret_cast<std::uint64_t>(param), false, "guest CreateThread",
                                       stack_size, (flags & STACK_SIZE_PARAM_IS_A_RESERVATION) != 0u);
    if (!created.has_value()) {
        set_error(created.error().category == core::ErrorCategory::OutOfBounds ? ERROR_INVALID_PARAMETER
                                                                                : ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    if (tid != nullptr) {
        *tid = created->host_thread_id;
    }
    return static_cast<HANDLE>(created->host_handle);
}

BOOL WINAPI k_GetExitCodeThread(HANDLE h, LPDWORD out) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (out == nullptr || rt == nullptr) {
        set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (h == GetCurrentThread()) {
        *out = kStillActive;
        return TRUE;
    }
    const auto issued = find_issued(*rt, h);
    if (!issued.has_value() || issued->kind != IssuedKind::Thread || rt->guest_handles == nullptr) {
        invalid_handle(current_runtime(), "GetExitCodeThread", h);
        return FALSE;
    }
    auto obj = rt->guest_handles->resolve_as<kernel::GuestThread>(
        issued->guest_handle, kernel::KernelObjectType::Thread, kernel::kAccessSynchronize);
    if (!obj.has_value()) {
        invalid_handle(current_runtime(), "GetExitCodeThread", h);
        return FALSE;
    }
    const kernel::GuestThreadInfo info = obj.value()->info();
    switch (info.state) {
        case kernel::GuestThreadState::Completed:
            *out = static_cast<DWORD>(info.exit_code);
            break;
        case kernel::GuestThreadState::Faulted:
            *out = info.seh_exception_code;
            break;
        default:
            *out = kStillActive;
            break;
    }
    return TRUE;
}

// ---- Waits ----------------------------------------------------------------------------------------------

DWORD WINAPI k_WaitForSingleObjectEx(HANDLE h, DWORD ms, BOOL alertable) noexcept {
    GuestRuntime* const rt = current_runtime();
    HANDLE t = translate_waitable(rt, h);
    if (t == nullptr) {
        if (rt != nullptr && rt->priv != nullptr) {
            // R2: private mode - a handle this guest was not issued is never passed on.
            if (priv::classify_guest_handle(h) == priv::GuestHandleKind::Foreign) {
                priv::refuse_foreign_handle("WaitForSingleObject", h);
            } else {
                set_error(ERROR_INVALID_HANDLE);
            }
            return WAIT_FAILED;
        }
        if (alertable == FALSE && g_prev.wait_single != nullptr) {
            return g_prev.wait_single(h, ms);
        }
        set_error(ERROR_INVALID_HANDLE);
        return WAIT_FAILED;
    }
    void* arr[1] = {t};
    return cancellable_wait(arr, 1u, false, ms, alertable != FALSE);
}

DWORD WINAPI k_WaitForSingleObject(HANDLE h, DWORD ms) noexcept {
    return k_WaitForSingleObjectEx(h, ms, FALSE);
}

DWORD WINAPI k_WaitForMultipleObjectsEx(DWORD n, const HANDLE* hs, BOOL all, DWORD ms, BOOL alertable) noexcept {
    if (hs == nullptr || n == 0u || n > MAXIMUM_WAIT_OBJECTS) {
        set_error(ERROR_INVALID_PARAMETER);
        return WAIT_FAILED;
    }
    GuestRuntime* const rt = current_runtime();
    void* arr[MAXIMUM_WAIT_OBJECTS];
    for (DWORD i = 0; i < n; ++i) {
        HANDLE t = translate_waitable(rt, hs[i]);
        if (t == nullptr) {
            if (rt != nullptr && rt->priv != nullptr &&
                priv::classify_guest_handle(hs[i]) == priv::GuestHandleKind::Foreign) {
                priv::refuse_foreign_handle("WaitForMultipleObjects", hs[i]);  // R2: recorded attempt
                return WAIT_FAILED;
            }
            set_error(ERROR_INVALID_HANDLE);
            return WAIT_FAILED;
        }
        arr[i] = t;
    }
    return cancellable_wait(arr, n, all != FALSE, ms, alertable != FALSE);
}

DWORD WINAPI k_WaitForMultipleObjects(DWORD n, const HANDLE* hs, BOOL all, DWORD ms) noexcept {
    return k_WaitForMultipleObjectsEx(n, hs, all, ms, FALSE);
}

DWORD WINAPI k_SleepEx(DWORD ms, BOOL alertable) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt != nullptr && rt->exit_event != nullptr && kernel::GuestThreadManager::current_thread_has_exit_anchor()) {
        if (ms == 0u) {
            exit_thread_if_cancelled();
            return marked_sleep(0u, alertable);
        }
        const DWORD w = marked_wait_single(static_cast<HANDLE>(rt->exit_event), ms, alertable);
        if (w == WAIT_OBJECT_0) {
            end_current_guest_thread(rt->exit_code_snapshot());
        }
        return (w == WAIT_IO_COMPLETION) ? WAIT_IO_COMPLETION : 0u;
    }
    return marked_sleep(ms, alertable);
}

void WINAPI k_Sleep(DWORD ms) noexcept {
    (void)k_SleepEx(ms, FALSE);
}

// Condition variables (V3B-1): every condition-variable function is served by the runtime's own queue
// (priv::cv_sleep / priv::cv_wake in private_sync.cpp), in both runtime modes. The guest's CONDITION_VARIABLE
// storage is never read or written after InitializeConditionVariable, so the native implementation and the
// runtime's never share one variable. A wait stays a cancellation point without ever leaving the queue between
// slices, so no wake-up can be lost; it returns only for a wake, the caller's timeout or never (cancelled).

BOOL WINAPI k_SleepConditionVariableSRW(PCONDITION_VARIABLE cv, PSRWLOCK lock, DWORD ms, ULONG flags) noexcept {
    if ((flags & ~static_cast<ULONG>(CONDITION_VARIABLE_LOCKMODE_SHARED)) != 0u) {
        set_error(ERROR_INVALID_PARAMETER);  // measured natively (87)
        return FALSE;
    }
    const priv::CvLock kind = (flags & CONDITION_VARIABLE_LOCKMODE_SHARED) != 0u ? priv::CvLock::SrwShared
                                                                                 : priv::CvLock::SrwExclusive;
    return priv::cv_sleep(cv, kind, lock, ms);
}

BOOL WINAPI k_SleepConditionVariableCS(PCONDITION_VARIABLE cv, PCRITICAL_SECTION cs, DWORD ms) noexcept {
    return priv::cv_sleep(cv, priv::CvLock::CriticalSection, cs, ms);
}

void WINAPI k_InitializeConditionVariable(PCONDITION_VARIABLE cv) noexcept {
    ::InitializeConditionVariable(cv);  // the all-zero initial value; never read afterwards
}

void WINAPI k_WakeConditionVariable(PCONDITION_VARIABLE cv) noexcept {
    priv::cv_wake(cv, /*all=*/false);
}

void WINAPI k_WakeAllConditionVariable(PCONDITION_VARIABLE cv) noexcept {
    priv::cv_wake(cv, /*all=*/true);
}

// The cancellable implementation of both modes (V3A-4; it counts the service call). Not noexcept: the guest
// callback's exceptions pass through.
BOOL WINAPI k_InitOnceExecuteOnce(PINIT_ONCE once, PINIT_ONCE_FN fn, PVOID param, LPVOID* ctx) {
    return priv::p_InitOnceExecuteOnce(once, fn, param, ctx);
}

// ---- Semaphores / mutexes (unnamed only) ---------------------------------------------------------------

HANDLE issue_sync_object(HANDLE h, IssuedKind kind, std::string_view function) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (h == nullptr) {
        return nullptr;
    }
    if (rt == nullptr || !track_issued(*rt, h, kind, function)) {
        (void)::CloseHandle(h);
        set_error(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    return h;
}

[[nodiscard]] bool refuse_named(const void* name, std::string_view what) noexcept {
    if (name == nullptr) {
        return false;
    }
    if (GuestRuntime* const rt = current_runtime(); rt != nullptr) {
        rt->record_refusal(what, "named kernel objects are not supported for guest processes");
    }
    set_error(ERROR_ACCESS_DENIED);
    return true;
}

HANDLE WINAPI k_CreateSemaphoreExW(LPSECURITY_ATTRIBUTES, LONG initial, LONG maximum, LPCWSTR name, DWORD,
                                   DWORD) noexcept {
    if (refuse_named(name, "CreateSemaphore")) {
        return nullptr;
    }
    return issue_sync_object(::CreateSemaphoreW(nullptr, initial, maximum, nullptr), IssuedKind::Semaphore,
                             "CreateSemaphore");
}

HANDLE WINAPI k_CreateSemaphoreW(LPSECURITY_ATTRIBUTES sa, LONG initial, LONG maximum, LPCWSTR name) noexcept {
    note_service_call(ServiceKind::Other);
    return k_CreateSemaphoreExW(sa, initial, maximum, name, 0u, 0u);
}

HANDLE WINAPI k_CreateSemaphoreA(LPSECURITY_ATTRIBUTES, LONG initial, LONG maximum, LPCSTR name) noexcept {
    if (refuse_named(name, "CreateSemaphore")) {
        return nullptr;
    }
    return issue_sync_object(::CreateSemaphoreW(nullptr, initial, maximum, nullptr), IssuedKind::Semaphore,
                             "CreateSemaphore");
}

HANDLE WINAPI k_CreateSemaphoreExA(LPSECURITY_ATTRIBUTES sa, LONG initial, LONG maximum, LPCSTR name, DWORD,
                                   DWORD) noexcept {
    return k_CreateSemaphoreA(sa, initial, maximum, name);
}

BOOL WINAPI k_ReleaseSemaphore(HANDLE h, LONG count, LPLONG prev) noexcept {
    GuestRuntime* const rt = current_runtime();
    const auto issued = (rt != nullptr) ? find_issued(*rt, h) : std::nullopt;
    if (!issued.has_value() || issued->kind != IssuedKind::Semaphore) {
        invalid_handle(current_runtime(), "ReleaseSemaphore", h);
        return FALSE;
    }
    return ::ReleaseSemaphore(h, count, prev);
}

HANDLE WINAPI k_CreateMutexExW(LPSECURITY_ATTRIBUTES, LPCWSTR name, DWORD flags, DWORD) noexcept {
    note_service_call(ServiceKind::Other);
    if (refuse_named(name, "CreateMutex")) {
        return nullptr;
    }
    return issue_sync_object(::CreateMutexW(nullptr, (flags & CREATE_MUTEX_INITIAL_OWNER) != 0u, nullptr),
                             IssuedKind::Mutex, "CreateMutex");
}

HANDLE WINAPI k_CreateMutexW(LPSECURITY_ATTRIBUTES sa, BOOL owner, LPCWSTR name) noexcept {
    note_service_call(ServiceKind::Other);
    return k_CreateMutexExW(sa, name, owner ? CREATE_MUTEX_INITIAL_OWNER : 0u, 0u);
}

HANDLE WINAPI k_CreateMutexA(LPSECURITY_ATTRIBUTES, BOOL owner, LPCSTR name) noexcept {
    if (refuse_named(name, "CreateMutex")) {
        return nullptr;
    }
    return issue_sync_object(::CreateMutexW(nullptr, owner, nullptr), IssuedKind::Mutex, "CreateMutex");
}

HANDLE WINAPI k_CreateMutexExA(LPSECURITY_ATTRIBUTES sa, LPCSTR name, DWORD flags, DWORD) noexcept {
    return k_CreateMutexA(sa, (flags & CREATE_MUTEX_INITIAL_OWNER) != 0u, name);
}

BOOL WINAPI k_ReleaseMutex(HANDLE h) noexcept {
    GuestRuntime* const rt = current_runtime();
    const auto issued = (rt != nullptr) ? find_issued(*rt, h) : std::nullopt;
    if (!issued.has_value() || issued->kind != IssuedKind::Mutex) {
        invalid_handle(current_runtime(), "ReleaseMutex", h);
        return FALSE;
    }
    return ::ReleaseMutex(h);
}

BOOL WINAPI k_CloseHandle(HANDLE h) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt != nullptr) {
        IssuedHandle rec{};
        {
            const auto issued = find_issued(*rt, h);
            if (issued.has_value() && issued->kind == IssuedKind::FindFile) {
                set_error(ERROR_INVALID_HANDLE);
                return FALSE;
            }
        }
        if (untrack_issued(*rt, h, &rec)) {
            return ::CloseHandle(h);
        }
        if (is_host_std_handle(h)) {
            rt->record_refusal("CloseHandle", "closing a host standard handle");
            set_error(ERROR_ACCESS_DENIED);
            return FALSE;
        }
    }
    if (g_prev.close_handle != nullptr) {
        return g_prev.close_handle(h);
    }
    set_error(ERROR_INVALID_HANDLE);
    return FALSE;
}

// ---- FLS ------------------------------------------------------------------------------------------------

DWORD WINAPI k_FlsAlloc(PFLS_CALLBACK_FUNCTION cb) noexcept {
    note_service_call(ServiceKind::Other);
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr) {
        set_error(ERROR_NO_MORE_ITEMS);
        return FLS_OUT_OF_INDEXES;
    }
    std::lock_guard lock{rt->mutex};
    for (std::size_t i = 0; i < kMaxFlsSlots; ++i) {
        if (!rt->fls_slots[i].in_use) {
            rt->fls_slots[i].in_use = true;
            rt->fls_slots[i].callback = reinterpret_cast<void (*)(void*) noexcept>(cb);
            thread_fls_values()[i] = nullptr;
            return static_cast<DWORD>(i);
        }
    }
    set_error(ERROR_NO_MORE_ITEMS);
    return FLS_OUT_OF_INDEXES;
}

// X13: thread_fls_get / thread_fls_set - a value set before the slot was last freed reads as NULL.
PVOID WINAPI k_FlsGetValue(DWORD i) noexcept {
    GuestRuntime* const rt = current_runtime();
    void* v = nullptr;
    if (rt == nullptr || i >= kMaxFlsSlots || !thread_fls_get(*rt, i, &v)) {
        set_error(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    set_error(ERROR_SUCCESS);
    return v;
}

BOOL WINAPI k_FlsSetValue(DWORD i, PVOID v) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr || i >= kMaxFlsSlots || !thread_fls_set(*rt, i, v)) {
        set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    return TRUE;
}

BOOL WINAPI k_FlsFree(DWORD i) noexcept {
    // X13 (V3B-24): free_fls_slot (inside the slot's own callback the callback does not run again).
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr || i >= kMaxFlsSlots || !free_fls_slot(*rt, i)) {
        set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    return TRUE;
}

// ---- Sandboxed file queries --------------------------------------------------------------------------

// Win32 error of a path query (GetFileAttributes*, FindFirstFile*) whose path is not in the guest's
// view. The guest's file system is its package root on one drive: a path on another drive names a
// directory that does not exist (natively ERROR_PATH_NOT_FOUND, measured), a name with characters a
// path cannot hold is ERROR_INVALID_NAME (measured), a path that resolves to a missing location is
// ERROR_PATH_NOT_FOUND. Device / UNC paths, DOS device names, traversal above the root and reparse
// escapes stay ERROR_ACCESS_DENIED: those name something that exists but is deliberately refused.
// (ERROR_ACCESS_DENIED for a merely missing path made the runtime's _tempnam probe loop: it retries
// names while access() reports EACCES.)
[[nodiscard]] DWORD path_query_error(const GuestRuntime& rt, LPCWSTR name, const core::Error& e) noexcept {
    if (e.category == core::ErrorCategory::PlatformWin32 && e.os_code != 0u) {
        return static_cast<DWORD>(e.os_code);  // the resolver measured the native code ("name.::$DATA": 2)
    }
    if (e.category != core::ErrorCategory::PermissionDenied) {
        return (e.category == core::ErrorCategory::OutOfMemory) ? ERROR_NOT_ENOUGH_MEMORY : ERROR_PATH_NOT_FOUND;
    }
    const std::wstring_view p{name};
    const auto is_sep = [](wchar_t c) { return c == L'\\' || c == L'/'; };
    const auto lower = [](wchar_t c) { return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + 32) : c; };
    if (p.size() >= 2u && is_sep(p[0]) && is_sep(p[1])) {
        return ERROR_ACCESS_DENIED;  // UNC and device paths
    }
    const bool has_drive = p.size() >= 2u && p[1] == L':';
    const std::wstring_view rest = has_drive ? p.substr(2) : p;
    // A ':' the resolver refused (a stream or a drive inside the path). Wildcards and the other invalid
    // characters come back from the resolver as ERROR_INVALID_NAME / ERROR_PATH_NOT_FOUND (V3A-10), so a
    // refused search pattern (an escape) stays ERROR_ACCESS_DENIED although its last component has wildcards.
    if (rest.find(L':') != std::wstring_view::npos) {
        return ERROR_INVALID_NAME;
    }
    if (has_drive && !rt.guest_root.empty() && lower(p[0]) != lower(rt.guest_root[0]) && !rt.names_writable_drive(p)) {
        return ERROR_PATH_NOT_FOUND;
    }
    return ERROR_ACCESS_DENIED;
}

// Win32 error of a failed sandboxed open: the platform's own code when there is one (missing file
// ERROR_FILE_NOT_FOUND, missing directory ERROR_PATH_NOT_FOUND, as natively), ERROR_ACCESS_DENIED
// for a refused one.
[[nodiscard]] DWORD open_error(const core::Error& e) noexcept {
    if (e.category == core::ErrorCategory::PermissionDenied) {
        return ERROR_ACCESS_DENIED;
    }
    if (e.category == core::ErrorCategory::PlatformWin32 && e.os_code != 0u) {
        return static_cast<DWORD>(e.os_code);
    }
    return ERROR_FILE_NOT_FOUND;
}

// Host path a path query acts on: the guest path resolved inside the package root - or inside the writable
// mounted drive's root when it names that drive (same normalization) -, canonicalized, and still inside that
// root afterwards (a reparse point cannot lead out).
[[nodiscard]] core::Result<std::filesystem::path> guest_query_path(GuestRuntime& rt, std::wstring_view name) noexcept {
    if (rt.names_writable_drive(name)) {
        return rt.resolve_guest_any_host_path(name);
    }
    return rt.resolve_guest_host_path(name);
}

// Private mode (V3A-10): is `name` a NUL device form (priv::nul_device_form)? Serve: *host_name is the device
// name the host queries; *missing: the directory before it does not exist (ERROR_PATH_NOT_FOUND).
[[nodiscard]] bool private_nul_query(GuestRuntime& rt, LPCWSTR name, std::wstring* host_name, bool* missing) noexcept {
    if (rt.priv == nullptr) {
        return false;
    }
    switch (priv::nul_device_form(rt, name, host_name)) {
    case priv::NulForm::Serve:
        *missing = false;
        return true;
    case priv::NulForm::Missing:
        *missing = true;
        return true;
    case priv::NulForm::NotNul:
        break;
    }
    return false;
}

[[nodiscard]] bool ends_with_separator(std::wstring_view n) noexcept {
    return !n.empty() && (n.back() == L'\\' || n.back() == L'/');
}

// The host name a path query acts on. Private mode (V3A-10) keeps the guest's trailing separator: the file
// system answers a separator after a file natively (measured: ERROR_DIRECTORY on one volume, success on another).
[[nodiscard]] std::wstring query_host_name(const GuestRuntime& rt, LPCWSTR name, const std::filesystem::path& host) {
    std::wstring h = host.wstring();
    if (rt.priv != nullptr && ends_with_separator(name) && !h.empty() && h.back() != L'\\') {
        h.push_back(L'\\');
    }
    return h;
}

DWORD WINAPI k_GetFileAttributesW(LPCWSTR name) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr || name == nullptr) {
        set_error(ERROR_INVALID_PARAMETER);
        return INVALID_FILE_ATTRIBUTES;
    }
    try {
        std::wstring nul;
        if (bool missing = false; private_nul_query(*rt, name, &nul, &missing)) {
            if (missing) {
                set_error(ERROR_PATH_NOT_FOUND);
                return INVALID_FILE_ATTRIBUTES;
            }
            const DWORD a = ::GetFileAttributesW(nul.c_str());
            set_error(::GetLastError());
            return a;
        }
    } catch (...) {
        set_error(ERROR_NOT_ENOUGH_MEMORY);
        return INVALID_FILE_ATTRIBUTES;
    }
    auto host = guest_query_path(*rt, name);
    if (!host.has_value()) {
        set_error(path_query_error(*rt, name, host.error()));
        return INVALID_FILE_ATTRIBUTES;
    }
    DWORD a = INVALID_FILE_ATTRIBUTES;
    try {
        a = ::GetFileAttributesW(query_host_name(*rt, name, *host).c_str());
    } catch (...) {
        set_error(ERROR_NOT_ENOUGH_MEMORY);
        return INVALID_FILE_ATTRIBUTES;
    }
    if (a == INVALID_FILE_ATTRIBUTES) {
        set_error(::GetLastError());
    } else if ((a & FILE_ATTRIBUTE_DIRECTORY) != 0u && priv::has_default_stream_suffix(name)) {
        set_error(ERROR_ACCESS_DENIED);  // "dir::$DATA" names no directory (measured)
        return INVALID_FILE_ATTRIBUTES;
    }
    return a;
}

DWORD WINAPI k_GetFileAttributesA(LPCSTR name) noexcept {
    if (name == nullptr) {
        set_error(ERROR_INVALID_PARAMETER);
        return INVALID_FILE_ATTRIBUTES;
    }
    try {
        const std::wstring w = widen_acp(name);
        return k_GetFileAttributesW(w.c_str());
    } catch (...) {
        set_error(ERROR_NOT_ENOUGH_MEMORY);
        return INVALID_FILE_ATTRIBUTES;
    }
}

BOOL WINAPI k_GetFileAttributesExW(LPCWSTR name, GET_FILEEX_INFO_LEVELS level, LPVOID info) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr || name == nullptr) {
        set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    try {
        std::wstring nul;
        if (bool missing = false; private_nul_query(*rt, name, &nul, &missing)) {
            if (missing) {
                set_error(ERROR_PATH_NOT_FOUND);
                return FALSE;
            }
            const BOOL ok = ::GetFileAttributesExW(nul.c_str(), level, info);
            set_error(::GetLastError());
            return ok;
        }
    } catch (...) {
        set_error(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    auto host = guest_query_path(*rt, name);
    if (!host.has_value()) {
        set_error(path_query_error(*rt, name, host.error()));
        return FALSE;
    }
    if (priv::has_default_stream_suffix(name)) {
        const DWORD a = ::GetFileAttributesW(host->c_str());
        if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0u) {
            set_error(ERROR_ACCESS_DENIED);  // "dir::$DATA" names no directory (measured)
            return FALSE;
        }
    }
    BOOL ok = FALSE;
    try {
        ok = ::GetFileAttributesExW(query_host_name(*rt, name, *host).c_str(), level, info);
    } catch (...) {
        set_error(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    if (!ok) {
        set_error(::GetLastError());
    }
    return ok;
}

BOOL WINAPI k_GetFileAttributesExA(LPCSTR name, GET_FILEEX_INFO_LEVELS level, LPVOID info) noexcept {
    if (name == nullptr) {
        set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    try {
        const std::wstring w = widen_acp(name);
        return k_GetFileAttributesExW(w.c_str(), level, info);
    } catch (...) {
        set_error(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
}

HANDLE WINAPI k_FindFirstFileExW(LPCWSTR pattern, FINDEX_INFO_LEVELS level, LPVOID data, FINDEX_SEARCH_OPS op,
                                 LPVOID filter, DWORD flags) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr || pattern == nullptr) {
        set_error(ERROR_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
    }
    try {
        std::wstring p{pattern};
        std::replace(p.begin(), p.end(), L'/', L'\\');
        const std::size_t sep = p.find_last_of(L'\\');
        const std::wstring dir = (sep == std::wstring::npos) ? std::wstring{} : p.substr(0, sep + 1u);
        const std::wstring leaf = (sep == std::wstring::npos) ? p : p.substr(sep + 1u);
        std::wstring nul;
        bool nul_missing = false;
        const bool nul_form = private_nul_query(*rt, pattern, &nul, &nul_missing);
        if (nul_form && nul_missing) {
            set_error(ERROR_PATH_NOT_FOUND);
            return INVALID_HANDLE_VALUE;
        }
        if (!nul_form && (dir.find_first_of(L"*?") != std::wstring::npos || (leaf.empty() && rt->priv == nullptr))) {
            set_error(ERROR_INVALID_NAME);
            return INVALID_HANDLE_VALUE;
        }
        std::wstring host_pattern;
        if (nul_form) {
            host_pattern = nul;  // the NUL device (V3A-10): the host searches the device name itself
        } else {
            auto host_dir = guest_query_path(*rt, dir.empty() ? std::wstring_view{L"."} : std::wstring_view{dir});
            if (!host_dir.has_value()) {
                set_error(path_query_error(*rt, pattern, host_dir.error()));
                return INVALID_HANDLE_VALUE;
            }
            if (leaf.empty()) {
                // Private mode (V3A-10, measured): a pattern ending in a separator. A relative one naming a
                // directory below the current directory (the package root) fails with ERROR_INVALID_PARAMETER
                // whether it exists or not; any other is searched as the directory with the separator kept, and
                // the file system answers (ERROR_FILE_NOT_FOUND, ERROR_PATH_NOT_FOUND, ERROR_DIRECTORY).
                const bool relative = !(p.size() >= 2u && p[1] == L':') && !p.starts_with(L"\\");
                if (!rt->names_writable_drive(dir)) {  // (a writable-drive pattern is never relative)
                    const auto rel = rt->resolve_guest_read_path(dir);
                    if (relative && rel.has_value() && !rel->empty()) {
                        set_error(ERROR_INVALID_PARAMETER);
                        return INVALID_HANDLE_VALUE;
                    }
                }
                host_pattern = host_dir->wstring();
                if (host_pattern.empty() || host_pattern.back() != L'\\') {
                    host_pattern.push_back(L'\\');
                }
            } else {
                host_pattern = (*host_dir / leaf).wstring();
            }
        }
        HANDLE h = ::FindFirstFileExW(host_pattern.c_str(), level, data, op, filter, flags);
        if (h == INVALID_HANDLE_VALUE) {
            set_error(::GetLastError());
            return INVALID_HANDLE_VALUE;
        }
        if (!track_issued(*rt, h, IssuedKind::FindFile, "FindFirstFile")) {
            (void)::FindClose(h);
            set_error(ERROR_NOT_ENOUGH_MEMORY);
            return INVALID_HANDLE_VALUE;
        }
        return h;
    } catch (...) {
        set_error(ERROR_NOT_ENOUGH_MEMORY);
        return INVALID_HANDLE_VALUE;
    }
}

HANDLE WINAPI k_FindFirstFileW(LPCWSTR pattern, LPWIN32_FIND_DATAW data) noexcept {
    return k_FindFirstFileExW(pattern, FindExInfoStandard, data, FindExSearchNameMatch, nullptr, 0u);
}

void find_data_w_to_a(const WIN32_FIND_DATAW& w, LPWIN32_FIND_DATAA a) noexcept {
    std::memset(a, 0, sizeof(*a));
    a->dwFileAttributes = w.dwFileAttributes;
    a->ftCreationTime = w.ftCreationTime;
    a->ftLastAccessTime = w.ftLastAccessTime;
    a->ftLastWriteTime = w.ftLastWriteTime;
    a->nFileSizeHigh = w.nFileSizeHigh;
    a->nFileSizeLow = w.nFileSizeLow;
    a->dwReserved0 = w.dwReserved0;
    a->dwReserved1 = w.dwReserved1;
    (void)WideCharToMultiByte(CP_ACP, 0, w.cFileName, -1, a->cFileName, MAX_PATH, nullptr, nullptr);
    (void)WideCharToMultiByte(CP_ACP, 0, w.cAlternateFileName, -1, a->cAlternateFileName, 14, nullptr, nullptr);
}

HANDLE WINAPI k_FindFirstFileA(LPCSTR pattern, LPWIN32_FIND_DATAA data) noexcept {
    if (pattern == nullptr || data == nullptr) {
        set_error(ERROR_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
    }
    try {
        const std::wstring w = widen_acp(pattern);
        WIN32_FIND_DATAW wd{};
        HANDLE h = k_FindFirstFileW(w.c_str(), &wd);
        if (h != INVALID_HANDLE_VALUE) {
            find_data_w_to_a(wd, data);
        }
        return h;
    } catch (...) {
        set_error(ERROR_NOT_ENOUGH_MEMORY);
        return INVALID_HANDLE_VALUE;
    }
}

[[nodiscard]] bool is_find_handle(HANDLE h) noexcept {
    GuestRuntime* const rt = current_runtime();
    const auto issued = (rt != nullptr) ? find_issued(*rt, h) : std::nullopt;
    return issued.has_value() && issued->kind == IssuedKind::FindFile;
}

BOOL WINAPI k_FindNextFileW(HANDLE h, LPWIN32_FIND_DATAW data) noexcept {
    if (!is_find_handle(h)) {
        invalid_handle(current_runtime(), "FindNextFileW", h);
        return FALSE;
    }
    return ::FindNextFileW(h, data);
}

BOOL WINAPI k_FindNextFileA(HANDLE h, LPWIN32_FIND_DATAA data) noexcept {
    if (!is_find_handle(h) || data == nullptr) {
        invalid_handle(current_runtime(), "FindNextFileA", h);
        return FALSE;
    }
    WIN32_FIND_DATAW wd{};
    if (!::FindNextFileW(h, &wd)) {
        return FALSE;
    }
    find_data_w_to_a(wd, data);
    return TRUE;
}

BOOL WINAPI k_FindClose(HANDLE h) noexcept {
    GuestRuntime* const rt = current_runtime();
    IssuedHandle rec{};
    if (rt == nullptr || !is_find_handle(h) || !untrack_issued(*rt, h, &rec)) {
        invalid_handle(current_runtime(), "FindClose", h);
        return FALSE;
    }
    return ::FindClose(h);
}

DWORD WINAPI k_GetFileType(HANDLE h) noexcept {
    if (is_host_std_handle(h)) {
        return ::GetFileType(h);
    }
    GuestRuntime* const rt = current_runtime();
    if (rt != nullptr && rt->shim != nullptr && exec::shim_internal::is_file_handle(*rt->shim, h)) {
        return FILE_TYPE_DISK;
    }
    set_error(ERROR_INVALID_HANDLE);
    return FILE_TYPE_UNKNOWN;
}

HANDLE WINAPI k_CreateFileW(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disposition,
                            DWORD flags, HANDLE templ) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr || name == nullptr || rt->shim == nullptr) {
        set_error(ERROR_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
    }
    if (rt->names_writable_drive(name)) {
        // The writable mounted drive: the same open as the private runtime's CreateFileW.
        return priv::open_on_writable_drive(*rt, "CreateFile", name, access, share, sa, disposition, flags, templ);
    }
    constexpr DWORD kWriteAccess = GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA | DELETE |
                                   FILE_WRITE_ATTRIBUTES | FILE_WRITE_EA | WRITE_DAC | WRITE_OWNER;
    try {
        if ((access & kWriteAccess) != 0u || disposition != OPEN_EXISTING) {
            rt->record_refusal("CreateFile", "write/create access is not supported in M11-A: " + narrow_utf8(name));
            set_error(ERROR_ACCESS_DENIED);
            return INVALID_HANDLE_VALUE;
        }
        auto rel = rt->resolve_guest_read_path(name);
        if (!rel.has_value()) {
            // A name that does not exist (PlatformWin32 with its code) or a refused one.
            set_error(rel.error().category == core::ErrorCategory::PlatformWin32 && rel.error().os_code != 0u
                          ? static_cast<DWORD>(rel.error().os_code)
                          : ERROR_ACCESS_DENIED);
            return INVALID_HANDLE_VALUE;
        }
        const std::string rel_utf8 = narrow_utf8(rel->generic_wstring());
        auto h = exec::shim_internal::open_asset_handle(*rt->shim, rel_utf8);
        if (!h.has_value()) {
            set_error(open_error(h.error()));
            return INVALID_HANDLE_VALUE;
        }
        return static_cast<HANDLE>(*h);
    } catch (...) {
        set_error(ERROR_NOT_ENOUGH_MEMORY);
        return INVALID_HANDLE_VALUE;
    }
}

HANDLE WINAPI k_CreateFileA(LPCSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disposition,
                            DWORD flags, HANDLE templ) noexcept {
    if (name == nullptr) {
        set_error(ERROR_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
    }
    try {
        const std::wstring w = widen_acp(name);
        return k_CreateFileW(w.c_str(), access, share, sa, disposition, flags, templ);
    } catch (...) {
        set_error(ERROR_NOT_ENOUGH_MEMORY);
        return INVALID_HANDLE_VALUE;
    }
}

HANDLE WINAPI k_GetStdHandle(DWORD which) noexcept {
    return ::GetStdHandle(which);
}

BOOL WINAPI k_ReadFile(HANDLE h, LPVOID buf, DWORD n, LPDWORD read, LPOVERLAPPED ov) noexcept {
    (void)prepare_guest_access(buf, n, GuestMemoryAccess::Write);  // the host (or the package drive) writes it
    if (is_host_std_handle(h)) {
        const std::uint64_t t = priv::io_cancel_begin(h);  // a blocking read of a pipe/console is a cancellation point
        const BOOL ok = marked_read_file(h, buf, n, read, ov);
        priv::io_cancel_end(t);
        return ok;
    }
    if (g_prev.read_file != nullptr) {
        return g_prev.read_file(h, buf, n, read, ov);
    }
    set_error(ERROR_INVALID_HANDLE);
    return FALSE;
}

BOOL WINAPI k_WriteFile(HANDLE h, LPCVOID buf, DWORD n, LPDWORD written, LPOVERLAPPED ov) noexcept {
    (void)prepare_guest_access(buf, n, GuestMemoryAccess::Read);  // the host reads it
    if (is_host_std_handle(h)) {
        const std::uint64_t t = priv::io_cancel_begin(h);
        const BOOL ok = ::WriteFile(h, buf, n, written, ov);
        priv::io_cancel_end(t);
        return ok;
    }
    if (g_prev.write_file != nullptr) {
        return g_prev.write_file(h, buf, n, written, ov);
    }
    set_error(ERROR_INVALID_HANDLE);
    return FALSE;
}

DWORD WINAPI k_GetLastError() noexcept {
    return ::GetLastError();
}

void WINAPI k_SetLastError(DWORD e) noexcept {
    set_error(e);
}

// ---- Environment ---------------------------------------------------------------------------------------

[[nodiscard]] std::optional<std::wstring> env_lookup(GuestRuntime& rt, std::wstring_view name) {
    std::lock_guard lock{rt.mutex};
    for (const auto& [k, v] : rt.environment) {
        if (wiequals(k, name)) {
            return v;
        }
    }
    return std::nullopt;
}

DWORD WINAPI k_GetEnvironmentVariableW(LPCWSTR name, LPWSTR buf, DWORD size) noexcept {
    note_service_call(ServiceKind::Other);
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr || name == nullptr) {
        set_error(ERROR_INVALID_PARAMETER);
        return 0u;
    }
    try {
        const auto v = env_lookup(*rt, name);
        if (!v.has_value()) {
            set_error(ERROR_ENVVAR_NOT_FOUND);
            return 0u;
        }
        if (buf == nullptr || size <= v->size()) {
            return static_cast<DWORD>(v->size() + 1u);
        }
        std::memcpy(buf, v->c_str(), (v->size() + 1u) * sizeof(wchar_t));
        return static_cast<DWORD>(v->size());
    } catch (...) {
        set_error(ERROR_NOT_ENOUGH_MEMORY);
        return 0u;
    }
}

DWORD WINAPI k_GetEnvironmentVariableA(LPCSTR name, LPSTR buf, DWORD size) noexcept {
    note_service_call(ServiceKind::Other);
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr || name == nullptr) {
        set_error(ERROR_INVALID_PARAMETER);
        return 0u;
    }
    try {
        const auto v = env_lookup(*rt, widen_acp(name));
        if (!v.has_value()) {
            set_error(ERROR_ENVVAR_NOT_FOUND);
            return 0u;
        }
        const std::string a = narrow_acp(*v);
        if (buf == nullptr || size <= a.size()) {
            return static_cast<DWORD>(a.size() + 1u);
        }
        std::memcpy(buf, a.c_str(), a.size() + 1u);
        return static_cast<DWORD>(a.size());
    } catch (...) {
        set_error(ERROR_NOT_ENOUGH_MEMORY);
        return 0u;
    }
}

BOOL set_env(GuestRuntime& rt, std::wstring_view name, const wchar_t* value) {
    if (name.empty() || name.find(L'=') != std::wstring_view::npos) {
        set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    std::lock_guard lock{rt.mutex};
    auto it = std::find_if(rt.environment.begin(), rt.environment.end(),
                           [&](const auto& kv) { return wiequals(kv.first, name); });
    if (value == nullptr) {
        if (it == rt.environment.end()) {
            set_error(ERROR_ENVVAR_NOT_FOUND);
            return FALSE;
        }
        rt.environment.erase(it);
    } else if (it != rt.environment.end()) {
        it->second = value;
    } else {
        if (rt.environment.size() >= kMaxEnvironmentEntries) {
            set_error(ERROR_NOT_ENOUGH_MEMORY);
            return FALSE;
        }
        rt.environment.emplace_back(std::wstring{name}, std::wstring{value});
    }
    rt.rebuild_environment_views_unlocked();
    return TRUE;
}

BOOL WINAPI k_SetEnvironmentVariableW(LPCWSTR name, LPCWSTR value) noexcept {
    note_service_call(ServiceKind::Other);
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr || name == nullptr) {
        set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    try {
        return set_env(*rt, name, value);
    } catch (...) {
        set_error(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
}

BOOL WINAPI k_SetEnvironmentVariableA(LPCSTR name, LPCSTR value) noexcept {
    note_service_call(ServiceKind::Other);
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr || name == nullptr) {
        set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    try {
        const std::wstring wn = widen_acp(name);
        const std::wstring wv = (value != nullptr) ? widen_acp(value) : std::wstring{};
        return set_env(*rt, wn, value != nullptr ? wv.c_str() : nullptr);
    } catch (...) {
        set_error(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
}

// Environment blocks handed to the guest (V3A-1 / V3A-2): host-heap copies, each a member of this set from
// GetEnvironmentStrings* until FreeEnvironmentStrings*; the guest's leftovers are freed at process exit.
// A pointer that is not a member never reaches the host heap.
struct EnvBlocks {
    std::mutex m;
    std::unordered_set<void*> live;
};

EnvBlocks& env_blocks() noexcept {
    static EnvBlocks b;
    return b;
}

void* issue_env_block(const void* src, std::size_t bytes) noexcept {
    void* const copy = ::HeapAlloc(::GetProcessHeap(), 0, bytes);
    if (copy == nullptr) {
        set_error(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    std::memcpy(copy, src, bytes);
    EnvBlocks& b = env_blocks();
    std::lock_guard lock{b.m};
    try {
        b.live.insert(copy);
    } catch (...) {
        (void)::HeapFree(::GetProcessHeap(), 0, copy);
        set_error(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    return copy;
}

// Natively a pointer that is not a block of the process heap corrupts it: the process ends with
// STATUS_HEAP_CORRUPTION (as the private heap does for its own blocks, ADR-061 item 4).
[[noreturn]] void env_block_corruption(const char* api, const void* p) noexcept {
    constexpr std::uint32_t kStatusHeapCorruption = 0xC0000374u;
    if (GuestRuntime* const rt = current_runtime(); rt != nullptr) {
        char buf[96];
        (void)std::snprintf(buf, sizeof buf, "pointer %p is not an environment block issued to this guest", p);
        rt->record_refusal("KERNEL32.dll", api, buf);
        if (!rt->claim_exit(ExitCause::UnhandledFault, kStatusHeapCorruption, kStatusHeapCorruption, /*signal=*/false)) {
            rt->replace_exit_status(ExitCause::UnhandledFault, kStatusHeapCorruption, kStatusHeapCorruption);
        }
        rt->signal_exit();
    }
    end_current_guest_thread(kStatusHeapCorruption);
}

BOOL free_env_block(const char* api, void* block) noexcept {
    if (block == nullptr) {
        return TRUE;
    }
    bool member = false;
    {
        EnvBlocks& b = env_blocks();
        std::lock_guard lock{b.m};
        member = b.live.erase(block) != 0u;
    }
    if (!member) {
        env_block_corruption(api, block);
    }
    return ::HeapFree(::GetProcessHeap(), 0, block);
}

void release_env_blocks() noexcept {
    EnvBlocks& b = env_blocks();
    std::lock_guard lock{b.m};
    for (void* p : b.live) {
        (void)::HeapFree(::GetProcessHeap(), 0, p);
    }
    b.live.clear();
}

LPWCH WINAPI k_GetEnvironmentStringsW() noexcept {
    note_service_call(ServiceKind::Other);
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr) {
        return nullptr;
    }
    std::lock_guard lock{rt->mutex};
    return static_cast<LPWCH>(issue_env_block(rt->env_block_w.data(), rt->env_block_w.size() * sizeof(wchar_t)));
}

LPCH WINAPI k_GetEnvironmentStringsA() noexcept {
    note_service_call(ServiceKind::Other);
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr) {
        return nullptr;
    }
    std::lock_guard lock{rt->mutex};
    return static_cast<LPCH>(issue_env_block(rt->env_block_a.data(), rt->env_block_a.size()));
}

// The blocks above come from the host process heap and are released here (never by the guest heap).
BOOL WINAPI k_FreeEnvironmentStringsW(LPWCH block) noexcept {
    return free_env_block("FreeEnvironmentStringsW", block);
}

BOOL WINAPI k_FreeEnvironmentStringsA(LPCH block) noexcept {
    return free_env_block("FreeEnvironmentStringsA", block);
}

// ---- Policy tables -----------------------------------------------------------------------------------

struct Entry {
    std::string_view name;
    std::uintptr_t fn;
};

template <typename F>
[[nodiscard]] std::uintptr_t fp(F f) noexcept {
    return reinterpret_cast<std::uintptr_t>(f);
}

[[nodiscard]] const std::vector<Entry>& interposed_entries() {
    static const std::vector<Entry> kEntries = {
        {"GetModuleHandleW", fp(&k_GetModuleHandleW)},
        {"GetModuleHandleA", fp(&k_GetModuleHandleA)},
        {"GetModuleHandleExW", fp(&k_GetModuleHandleExW)},
        {"GetModuleHandleExA", fp(&k_GetModuleHandleExA)},
        {"GetModuleFileNameW", fp(&k_GetModuleFileNameW)},
        {"GetModuleFileNameA", fp(&k_GetModuleFileNameA)},
        {"LoadLibraryW", fp(&k_LoadLibraryW)},
        {"LoadLibraryA", fp(&k_LoadLibraryA)},
        {"LoadLibraryExW", fp(&k_LoadLibraryExW)},
        {"LoadLibraryExA", fp(&k_LoadLibraryExA)},
        {"FreeLibrary", fp(&k_FreeLibrary)},
        {"GetProcAddress", fp(&k_GetProcAddress)},
        {"GetStartupInfoW", fp(&k_GetStartupInfoW)},
        {"GetStartupInfoA", fp(&k_GetStartupInfoA)},
        {"GetCommandLineW", fp(&k_GetCommandLineW)},
        {"GetCommandLineA", fp(&k_GetCommandLineA)},
        {"GetCurrentProcess", fp(&k_GetCurrentProcess)},
        {"TerminateProcess", fp(&k_TerminateProcess)},
        {"ExitProcess", fp(&k_ExitProcess)},
        {"ExitThread", fp(&k_ExitThread)},
        {"CreateThread", fp(&k_CreateThread)},
        {"GetExitCodeThread", fp(&k_GetExitCodeThread)},
        {"SetUnhandledExceptionFilter", fp(&k_SetUnhandledExceptionFilter)},
        {"UnhandledExceptionFilter", fp(&k_UnhandledExceptionFilter)},
        {"IsDebuggerPresent", fp(&k_IsDebuggerPresent)},
        {"OutputDebugStringA", fp(&k_OutputDebugStringA)},
        {"OutputDebugStringW", fp(&k_OutputDebugStringW)},
        {"GetEnvironmentVariableW", fp(&k_GetEnvironmentVariableW)},
        {"GetEnvironmentVariableA", fp(&k_GetEnvironmentVariableA)},
        {"SetEnvironmentVariableW", fp(&k_SetEnvironmentVariableW)},
        {"SetEnvironmentVariableA", fp(&k_SetEnvironmentVariableA)},
        {"GetEnvironmentStringsW", fp(&k_GetEnvironmentStringsW)},
        {"GetEnvironmentStrings", fp(&k_GetEnvironmentStringsA)},
        {"GetEnvironmentStringsA", fp(&k_GetEnvironmentStringsA)},
        {"FreeEnvironmentStringsW", fp(&k_FreeEnvironmentStringsW)},
        {"FreeEnvironmentStringsA", fp(&k_FreeEnvironmentStringsA)},
        {"WaitForSingleObject", fp(&k_WaitForSingleObject)},
        {"WaitForSingleObjectEx", fp(&k_WaitForSingleObjectEx)},
        {"WaitForMultipleObjects", fp(&k_WaitForMultipleObjects)},
        {"WaitForMultipleObjectsEx", fp(&k_WaitForMultipleObjectsEx)},
        {"Sleep", fp(&k_Sleep)},
        {"SleepEx", fp(&k_SleepEx)},
        {"CreateSemaphoreW", fp(&k_CreateSemaphoreW)},
        {"CreateSemaphoreA", fp(&k_CreateSemaphoreA)},
        {"CreateSemaphoreExW", fp(&k_CreateSemaphoreExW)},
        {"CreateSemaphoreExA", fp(&k_CreateSemaphoreExA)},
        {"ReleaseSemaphore", fp(&k_ReleaseSemaphore)},
        {"CreateMutexW", fp(&k_CreateMutexW)},
        {"CreateMutexA", fp(&k_CreateMutexA)},
        {"CreateMutexExW", fp(&k_CreateMutexExW)},
        {"CreateMutexExA", fp(&k_CreateMutexExA)},
        {"ReleaseMutex", fp(&k_ReleaseMutex)},
        {"CloseHandle", fp(&k_CloseHandle)},
        {"InitializeConditionVariable", fp(&k_InitializeConditionVariable)},
        {"SleepConditionVariableCS", fp(&k_SleepConditionVariableCS)},
        {"SleepConditionVariableSRW", fp(&k_SleepConditionVariableSRW)},
        {"WakeConditionVariable", fp(&k_WakeConditionVariable)},
        {"WakeAllConditionVariable", fp(&k_WakeAllConditionVariable)},
        {"InitOnceExecuteOnce", fp(&k_InitOnceExecuteOnce)},
        {"FlsAlloc", fp(&k_FlsAlloc)},
        {"FlsGetValue", fp(&k_FlsGetValue)},
        {"FlsSetValue", fp(&k_FlsSetValue)},
        {"FlsFree", fp(&k_FlsFree)},
        {"GetFileAttributesW", fp(&k_GetFileAttributesW)},
        {"GetFileAttributesA", fp(&k_GetFileAttributesA)},
        {"GetFileAttributesExW", fp(&k_GetFileAttributesExW)},
        {"GetFileAttributesExA", fp(&k_GetFileAttributesExA)},
        {"GetFileType", fp(&k_GetFileType)},
        {"FindFirstFileW", fp(&k_FindFirstFileW)},
        {"FindFirstFileA", fp(&k_FindFirstFileA)},
        {"FindFirstFileExW", fp(&k_FindFirstFileExW)},
        {"FindNextFileW", fp(&k_FindNextFileW)},
        {"FindNextFileA", fp(&k_FindNextFileA)},
        {"FindClose", fp(&k_FindClose)},
        {"CreateFileW", fp(&k_CreateFileW)},
        {"CreateFileA", fp(&k_CreateFileA)},
        {"GetStdHandle", fp(&k_GetStdHandle)},
        {"ReadFile", fp(&k_ReadFile)},
        {"WriteFile", fp(&k_WriteFile)},
        {"GetLastError", fp(&k_GetLastError)},
        {"SetLastError", fp(&k_SetLastError)},
    };
    return kEntries;
}

// Pure helpers forwarded to the host KERNEL32 (no file-system, process-lifetime, thread-creation
// or guest-state side effects). Extended from import evidence; each name has one disposition.
constexpr std::string_view kKernel32PureForwards[] = {
    "RtlCaptureContext", "RtlLookupFunctionEntry", "RtlVirtualUnwind", "RtlUnwindEx", "RtlUnwind",
    "RtlPcToFileHeader", "RtlRestoreContext", "RtlCaptureStackBackTrace", "RaiseException",
    "InitializeSListHead", "InterlockedPushEntrySList", "InterlockedPopEntrySList", "InterlockedFlushSList",
    "QueryDepthSList", "InterlockedPushListSListEx", "IsProcessorFeaturePresent", "EncodePointer",
    "DecodePointer", "MultiByteToWideChar", "WideCharToMultiByte", "GetACP", "GetOEMCP", "GetCPInfo",
    "GetCPInfoExW", "IsValidCodePage", "lstrlenA", "lstrlenW", "lstrcmpA", "lstrcmpW", "lstrcmpiA",
    "lstrcmpiW", "GetSystemInfo", "GetNativeSystemInfo", "GetLocalTime", "GetSystemTime",
    "GetSystemTimePreciseAsFileTime", "GetTickCount", "FileTimeToSystemTime", "SystemTimeToFileTime",
    "FileTimeToLocalFileTime", "LocalFileTimeToFileTime", "SystemTimeToTzSpecificLocalTime",
    "GetTimeZoneInformation", "GetDynamicTimeZoneInformation", "GetCurrentThread",
    "GetCurrentProcessorNumber", "FlushProcessWriteBuffers", "InitializeCriticalSectionEx",
    "TryEnterCriticalSection", "TryAcquireSRWLockExclusive", "TryAcquireSRWLockShared", "InitOnceInitialize",
    "GetStringTypeW", "CompareStringW", "CompareStringEx", "LCMapStringW", "LCMapStringEx", "GetLocaleInfoW",
    "GetLocaleInfoEx", "GetUserDefaultLCID", "GetUserDefaultLocaleName", "IsValidLocale", "IsValidLocaleName",
    "GetThreadLocale", "LCIDToLocaleName", "LocaleNameToLCID",
    // (QueryPerformance*, GetTickCount64, SRW/critical sections, events, TLS, heap and the
    //  thread/process ids are bound by Win32ShimContext and therefore never reach this table.)
};

constexpr std::string_view kNtdllPureForwards[] = {
    "RtlCaptureContext", "RtlLookupFunctionEntry", "RtlVirtualUnwind", "RtlUnwindEx", "RtlUnwind",
    "RtlPcToFileHeader", "RtlRestoreContext", "RtlCaptureStackBackTrace", "RtlInitializeSListHead",
    "RtlInterlockedPushEntrySList", "RtlInterlockedPopEntrySList", "RtlInterlockedFlushSList",
    "RtlQueryDepthSList",
};

template <std::size_t N>
[[nodiscard]] bool in_list(const std::string_view (&list)[N], std::string_view name) noexcept {
    for (const auto e : list) {
        if (e == name) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] core::Result<core::HostVirtAddr> reject(GuestRuntime& rt, std::string_view provider,
                                                      const exec::ModuleImportRequest& req) {
    // No fallback: in private mode every import outside this policy has an explicit disposition
    // registered by install_private_import_policy (R2), or it is Rejected here.
    rt.record_import(provider, req.module_name, req.symbol_name, req.ordinal, req.by_ordinal,
                     ImportDisposition::Rejected, 0u);
    return std::unexpected(core::Error::make(core::ErrorCategory::UnsupportedFeature,
                                             "import rejected by the guest-process import policy"));
}

[[nodiscard]] core::Result<core::HostVirtAddr> forward_from(GuestRuntime& rt, std::string_view host_dll,
                                                            const exec::ModuleImportRequest& req) {
    void* const h = rt.host_module(host_dll);
    const std::string sym{req.symbol_name};
    FARPROC p = (h != nullptr) ? ::GetProcAddress(static_cast<HMODULE>(h), sym.c_str()) : nullptr;
    if (p == nullptr) {
        return reject(rt, kProviderKernel32, req);
    }
    const auto addr = reinterpret_cast<std::uintptr_t>(p);
    rt.record_import(kProviderKernel32, req.module_name, req.symbol_name, 0u, false,
                     ImportDisposition::HostForwarded, addr);
    return core::HostVirtAddr{addr};
}

[[nodiscard]] core::Result<core::HostVirtAddr> resolve_kernel32(GuestRuntime& rt, const exec::ModuleImportRequest& req) {
    if (req.by_ordinal || !in_list(kKernel32PureForwards, req.symbol_name)) {
        return reject(rt, kProviderKernel32, req);
    }
    return forward_from(rt, "kernel32", req);
}

[[nodiscard]] core::Result<core::HostVirtAddr> resolve_ntdll(GuestRuntime& rt, const exec::ModuleImportRequest& req) {
    if (req.by_ordinal || !in_list(kNtdllPureForwards, req.symbol_name)) {
        return reject(rt, kProviderKernel32, req);
    }
    return forward_from(rt, "ntdll", req);
}

// api-ms-win-core-* contracts re-resolve through KERNEL32 (same disposition, same binding).
[[nodiscard]] core::Result<core::HostVirtAddr> resolve_core_apiset(GuestRuntime& rt,
                                                                   const exec::ModuleImportRequest& req) {
    if (req.by_ordinal) {
        return reject(rt, kProviderKernel32, req);
    }
    auto r = rt.registry->resolve("KERNEL32.dll", req.symbol_name);
    if (!r.has_value()) {
        return reject(rt, kProviderKernel32, req);
    }
    ImportDisposition d = ImportDisposition::Interposed;
    std::string provider{kProviderKernel32};
    {
        std::lock_guard lock{rt.mutex};
        const auto it = rt.address_dispositions.find(r->value());
        if (it != rt.address_dispositions.end()) {
            d = it->second.first;
            provider = it->second.second;
        }
    }
    rt.record_import(provider, req.module_name, req.symbol_name, 0u, false, d, r->value());
    return r;
}

}  // namespace

core::Status Kernel32ProcessProvider::attach(const AbiProviderContext& ctx) noexcept {
    rt_ = runtime_from_context(ctx);
    if (rt_ == nullptr || ctx.registry == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "pz_kernel32 requires a pz::abi::GuestProcess context"));
    }
    try {
        exec::HostImportRegistry& reg = *ctx.registry;
        auto previous = [&](std::string_view n) -> std::uintptr_t {
            const auto r = reg.resolve("KERNEL32.dll", n);
            return r.has_value() ? static_cast<std::uintptr_t>(r->value()) : 0u;
        };
        g_prev.close_handle = reinterpret_cast<decltype(g_prev.close_handle)>(previous("CloseHandle"));
        g_prev.wait_single = reinterpret_cast<decltype(g_prev.wait_single)>(previous("WaitForSingleObject"));
        g_prev.read_file = reinterpret_cast<decltype(g_prev.read_file)>(previous("ReadFile"));
        g_prev.write_file = reinterpret_cast<decltype(g_prev.write_file)>(previous("WriteFile"));

        for (const auto& e : interposed_entries()) {
            for (const std::string_view mod : {std::string_view{"KERNEL32.dll"}, std::string_view{"KERNELBASE.dll"}}) {
                if (const auto st = reg.register_symbol(mod, e.name, core::HostVirtAddr{e.fn}); !st.has_value()) {
                    return st;
                }
                rt_->record_import(kProviderKernel32, mod, e.name, 0u, false, ImportDisposition::Interposed, e.fn);
            }
        }
        GuestRuntime* const rt = rt_;
        auto k32 = [rt](const exec::ModuleImportRequest& req) { return resolve_kernel32(*rt, req); };
        if (const auto st = reg.register_module_resolver("KERNEL32.dll", exec::ModuleResolverMatch::ExactName, k32); !st) {
            return st;
        }
        if (const auto st = reg.register_module_resolver("KERNELBASE.dll", exec::ModuleResolverMatch::ExactName, k32); !st) {
            return st;
        }
        if (const auto st = reg.register_module_resolver(
                "api-ms-win-core-", exec::ModuleResolverMatch::NamePrefix,
                [rt](const exec::ModuleImportRequest& req) { return resolve_core_apiset(*rt, req); });
            !st) {
            return st;
        }
        if (const auto st = reg.register_module_resolver(
                "ntdll.dll", exec::ModuleResolverMatch::ExactName,
                [rt](const exec::ModuleImportRequest& req) { return resolve_ntdll(*rt, req); });
            !st) {
            return st;
        }
        return core::Status{};
    } catch (...) {
        return std::unexpected(core::Error::make(core::ErrorCategory::OutOfMemory, "out of memory attaching pz_kernel32"));
    }
}

void Kernel32ProcessProvider::on_guest_process_exit() noexcept {
    // Every guest thread has stopped here (teardown drains them first; a quarantined guest never
    // reaches this): the private-mode Win32 state of this guest can be released. Its suspension notes are
    // written to the debug log first (X12: never while a guest thread can hold the runtime's mutex).
    if (rt_ != nullptr) {
        priv::write_suspension_debug_log(*rt_);
    }
    priv::release_private_win32_state();
    release_env_blocks();
    rt_ = nullptr;
    // g_prev holds the Win32 shim's static thunk addresses: identical for every guest and both modes,
    // set again by the next attach. Cleared so no stale value is used between guests.
    g_prev = PreviousShimThunks{};
}

std::optional<bool> priv::host_module_exports_name(HMODULE h, const char* name) noexcept {
    if (h == nullptr || name == nullptr) {
        return false;
    }
    return host_module_exports(h, name, false);
}

}  // namespace pz::abi::detail
