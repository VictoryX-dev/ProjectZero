// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-058: D3DCompiler bridge. In-memory compilation is the host's; every file access the
// compiler would perform on the guest's behalf (D3DCompileFromFile, D3DReadFileToBlob,
// D3D_COMPILE_STANDARD_FILE_INCLUDE) is redirected through GuestProcessServices path resolution
// and the read-only SandboxedFileSystem.
//
// Include semantics (public D3DCompile documentation):
//  * pInclude == D3D_COMPILE_STANDARD_FILE_INCLUDE: a default handler resolves includes relative to
//    the including file. The bridge substitutes a sandboxed handler with the same rule; absolute
//    include names are resolved as guest paths (outside the guest package root => refused).
//  * pInclude == nullptr: an #include is a compile error (unchanged; host behaviour).
//  * Guest-supplied ID3DInclude: passed through untouched.

#include "dxgi_internal.hpp"

#include <intrin.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

#include "pz/kernel/filesystem.hpp"

namespace pz::abi::dxgi_detail {

namespace {

constexpr std::size_t kMaxOpenIncludes = 256u;

[[nodiscard]] bool is_sep(wchar_t c) noexcept { return c == L'\\' || c == L'/'; }

[[nodiscard]] bool is_absolute_guest_path(std::wstring_view p) noexcept {
    return (!p.empty() && is_sep(p.front())) || (p.size() >= 2u && p[1] == L':');
}

[[nodiscard]] std::vector<std::wstring> split_components(std::wstring_view p) {
    std::vector<std::wstring> out;
    std::size_t start = 0;
    while (start <= p.size()) {
        std::size_t end = start;
        while (end < p.size() && !is_sep(p[end])) {
            ++end;
        }
        if (end > start) {
            out.emplace_back(p.substr(start, end - start));
        }
        start = end + 1u;
    }
    return out;
}

// Joins `rel` onto `base` and normalizes "." / ".."; nullopt if ".." would leave the guest
// package root.
[[nodiscard]] std::optional<std::wstring> join_normalized(const std::vector<std::wstring>& base,
                                                          std::wstring_view rel) {
    std::vector<std::wstring> parts = base;
    for (auto& c : split_components(rel)) {
        if (c == L".") {
            continue;
        }
        if (c == L"..") {
            if (parts.empty()) {
                return std::nullopt;
            }
            parts.pop_back();
            continue;
        }
        parts.push_back(std::move(c));
    }
    std::wstring joined;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i != 0u) {
            joined.push_back(L'\\');
        }
        joined += parts[i];
    }
    return joined;
}

[[nodiscard]] std::wstring widen(const char* s) {
    std::wstring out;
    if (s == nullptr || *s == '\0') {
        return out;
    }
    const int len = static_cast<int>(std::char_traits<char>::length(s));
    UINT cp = CP_UTF8;
    int need = MultiByteToWideChar(cp, MB_ERR_INVALID_CHARS, s, len, nullptr, 0);
    if (need <= 0) {
        cp = CP_ACP;
        need = MultiByteToWideChar(cp, 0, s, len, nullptr, 0);
    }
    if (need > 0) {
        out.resize(static_cast<std::size_t>(need));
        MultiByteToWideChar(cp, cp == CP_UTF8 ? MB_ERR_INVALID_CHARS : 0u, s, len, out.data(), need);
    }
    return out;
}

[[nodiscard]] std::string narrow(std::wstring_view w) {
    std::string out;
    if (w.empty()) {
        return out;
    }
    const int need = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (need > 0) {
        out.resize(static_cast<std::size_t>(need));
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), need, nullptr, nullptr);
    }
    return out;
}

[[nodiscard]] HRESULT hresult_from(const core::Error& e) noexcept {
    switch (e.category) {
        case core::ErrorCategory::PermissionDenied:
            return E_ACCESSDENIED;
        case core::ErrorCategory::OutOfMemory:
            return E_OUTOFMEMORY;
        case core::ErrorCategory::OutOfBounds:
            return HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);
        case core::ErrorCategory::InvalidArgument:
            return E_INVALIDARG;
        case core::ErrorCategory::PlatformWin32:
            return e.os_code != 0u ? HRESULT_FROM_WIN32(e.os_code) : E_FAIL;
        default:
            return E_FAIL;
    }
}

struct LoadedFile {
    std::vector<char> bytes{};
    std::vector<std::wstring> dir{};  // Directory components relative to the guest package root.
    std::wstring package_relative{};  // Resolved path relative to the guest package root ('\\').
};

// Virtual root used to name package-relative shader files in compiler diagnostics. The host
// compiler turns a relative pSourceName into an absolute path against the *host* current
// directory; a UNC-form name is already absolute and is reported unchanged.
constexpr std::wstring_view kGuestSourceRoot = L"\\\\guest-package\\";

// Reads an overlapped-mode sandbox handle completely.
[[nodiscard]] HRESULT read_all(HANDLE h, std::uint64_t size, std::vector<char>& out) noexcept {
    try {
        out.resize(static_cast<std::size_t>(size));
    } catch (...) {
        return E_OUTOFMEMORY;
    }
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (ev == nullptr) {
        return HRESULT_FROM_WIN32(GetLastError());
    }
    std::uint64_t done = 0;
    HRESULT hr = S_OK;
    while (done < size) {
        const DWORD chunk = static_cast<DWORD>((size - done) > (1u << 20u) ? (1u << 20u) : (size - done));
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(done & 0xFFFFFFFFu);
        ov.OffsetHigh = static_cast<DWORD>(done >> 32u);
        // Low-order bit set: no completion-port notification even if the handle is associated.
        ov.hEvent = reinterpret_cast<HANDLE>(reinterpret_cast<std::uintptr_t>(ev) | 1u);
        DWORD got = 0;
        if (ReadFile(h, out.data() + done, chunk, nullptr, &ov) == FALSE && GetLastError() != ERROR_IO_PENDING) {
            hr = HRESULT_FROM_WIN32(GetLastError());
            break;
        }
        if (GetOverlappedResult(h, &ov, &got, TRUE) == FALSE) {
            hr = HRESULT_FROM_WIN32(GetLastError());
            break;
        }
        if (got == 0u) {
            hr = HRESULT_FROM_WIN32(ERROR_HANDLE_EOF);
            break;
        }
        done += got;
    }
    CloseHandle(ev);
    return hr;
}

[[nodiscard]] HRESULT load_guest_file(BridgeState& st, std::wstring_view guest_path, std::size_t budget,
                                      LoadedFile& out) noexcept {
    GuestProcessServices* proc = nullptr;
    {
        std::lock_guard lk(st.mu);
        proc = st.process;
    }
    if (proc == nullptr) {
        return E_UNEXPECTED;
    }
    auto rel = proc->resolve_guest_read_path(guest_path);
    if (!rel.has_value()) {
        st.sandbox_rejections.fetch_add(1u, std::memory_order_relaxed);
        diag(core::DiagnosticCategory::UnsupportedShaderConstruct, rel.error().category, kSubsystemCompiler,
             "shader source path refused by guest path resolution");
        return hresult_from(rel.error());
    }
    kernel::SandboxedFileSystem* fs = proc->asset_filesystem();
    if (fs == nullptr) {
        return E_UNEXPECTED;
    }
    std::string utf8;
    try {
        const std::u8string u8 = rel->generic_u8string();
        utf8.assign(u8.begin(), u8.end());
        const std::wstring generic = rel->generic_wstring();
        out.dir = split_components(generic);
        out.package_relative.clear();
        for (std::size_t i = 0; i < out.dir.size(); ++i) {
            if (i != 0u) {
                out.package_relative.push_back(L'\\');
            }
            out.package_relative += out.dir[i];
        }
        if (!out.dir.empty()) {
            out.dir.pop_back();
        }
    } catch (...) {
        return E_OUTOFMEMORY;
    }
    auto file = fs->open_file_read_only(utf8);
    if (!file.has_value()) {
        if (file.error().category == core::ErrorCategory::PermissionDenied) {
            st.sandbox_rejections.fetch_add(1u, std::memory_order_relaxed);
            diag(core::DiagnosticCategory::UnsupportedShaderConstruct, core::ErrorCategory::PermissionDenied,
                 kSubsystemCompiler, "shader source path refused by SandboxedFileSystem");
        }
        return hresult_from(file.error());
    }
    const std::uint64_t size = file->get()->file_size();
    if (size > budget) {
        diag(core::DiagnosticCategory::UnsupportedShaderConstruct, core::ErrorCategory::OutOfBounds,
             kSubsystemCompiler, "shader source exceeds max_shader_source_bytes", size);
        return HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);
    }
    return read_all(file->get()->native_handle(), size, out.bytes);
}

// ID3DInclude reading through the sandbox, relative to the including file.
class SandboxedInclude final : public ID3DInclude {
public:
    SandboxedInclude(BridgeState& st, std::vector<std::wstring> root_dir) noexcept
        : st_(st), root_dir_(std::move(root_dir)), budget_(st.cfg.max_shader_source_bytes) {}

    SandboxedInclude(const SandboxedInclude&) = delete;
    SandboxedInclude& operator=(const SandboxedInclude&) = delete;
    ~SandboxedInclude() = default;

    HRESULT __stdcall Open(D3D_INCLUDE_TYPE, LPCSTR name, LPCVOID parent, LPCVOID* data, UINT* bytes) override {
        if (name == nullptr || data == nullptr || bytes == nullptr) {
            return E_INVALIDARG;
        }
        *data = nullptr;
        *bytes = 0;
        try {
            if (open_.size() >= kMaxOpenIncludes || open_.size() >= st_.cfg.max_include_depth) {
                diag(core::DiagnosticCategory::UnsupportedShaderConstruct, core::ErrorCategory::OutOfBounds,
                     kSubsystemCompiler, "#include depth limit reached");
                return E_FAIL;
            }
            const std::vector<std::wstring>* base = &root_dir_;
            for (const auto& f : open_) {
                if (f->bytes.data() == parent) {
                    base = &f->dir;
                }
            }
            const std::wstring wname = widen(name);
            std::wstring guest_path;
            if (is_absolute_guest_path(wname)) {
                guest_path = wname;
            } else {
                auto joined = join_normalized(*base, wname);
                if (!joined.has_value()) {
                    st_.sandbox_rejections.fetch_add(1u, std::memory_order_relaxed);
                    diag(core::DiagnosticCategory::UnsupportedShaderConstruct, core::ErrorCategory::PermissionDenied,
                         kSubsystemCompiler, "#include path escapes the guest package root");
                    return E_ACCESSDENIED;
                }
                guest_path = std::move(*joined);
            }
            auto file = std::make_unique<LoadedFile>();
            const HRESULT hr = load_guest_file(st_, guest_path, budget_ - used_, *file);
            if (FAILED(hr)) {
                return hr;
            }
            if (file->bytes.size() > 0xFFFFFFFFu) {
                return HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);
            }
            used_ += file->bytes.size();
            if (file->bytes.empty()) {
                file->bytes.push_back('\n');  // Non-null data pointer for an empty include.
            }
            *data = file->bytes.data();
            *bytes = static_cast<UINT>(file->bytes.size());
            open_.push_back(std::move(file));
            return S_OK;
        } catch (...) {
            return E_OUTOFMEMORY;
        }
    }

    HRESULT __stdcall Close(LPCVOID data) override {
        for (auto it = open_.begin(); it != open_.end(); ++it) {
            if ((*it)->bytes.data() == data) {
                open_.erase(it);
                return S_OK;
            }
        }
        return S_OK;
    }

private:
    BridgeState& st_;
    std::vector<std::wstring> root_dir_;
    std::size_t budget_;
    std::size_t used_{0};
    std::vector<std::unique_ptr<LoadedFile>> open_{};
};

[[nodiscard]] bool is_standard_include(ID3DInclude* inc) noexcept {
    return inc == D3D_COMPILE_STANDARD_FILE_INCLUDE;
}

// Base directory for includes of an in-memory compile: the directory of pSourceName when it names
// a guest file that resolves inside the package, otherwise the guest package root.
[[nodiscard]] std::vector<std::wstring> include_root_for_source(BridgeState& st, const char* source_name) {
    std::vector<std::wstring> dir;
    if (source_name == nullptr) {
        return dir;
    }
    GuestProcessServices* proc = nullptr;
    {
        std::lock_guard lk(st.mu);
        proc = st.process;
    }
    if (proc == nullptr) {
        return dir;
    }
    const std::wstring wname = widen(source_name);
    if (!is_absolute_guest_path(wname)) {
        // Relative names are taken lexically (no resolution call: pSourceName is often a label
        // such as "VS" rather than a file, and must not produce sandbox diagnostics).
        if (auto joined = join_normalized({}, wname); joined.has_value()) {
            dir = split_components(*joined);
            if (!dir.empty()) {
                dir.pop_back();
            }
        }
        return dir;
    }
    if (auto rel = proc->resolve_guest_read_path(wname); rel.has_value()) {
        dir = split_components(rel->generic_wstring());
        if (!dir.empty()) {
            dir.pop_back();
        }
    }
    return dir;
}

// pSourceName handed to the host compiler for an in-memory compile. The host compiler reports a
// relative name (and a null name, as "Shader@0x<pSrcData>") against the *host* current
// directory; such names are rooted at kGuestSourceRoot instead (lexically normalized, ".." clamped
// at the root), so guest-visible diagnostics never contain a host path. Absolute guest names and
// the empty name (reported without any file name) are passed unchanged.
[[nodiscard]] const char* guest_source_name(const char* name, LPCVOID src, std::string& storage) {
    if (name == nullptr) {
        char label[40];
        const int n = std::snprintf(label, sizeof(label), "Shader@0x%016llX",
                                    static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(src)));
        storage = narrow(kGuestSourceRoot);
        storage.append(label, n > 0 ? static_cast<std::size_t>(n) : 0u);
        return storage.c_str();
    }
    if (*name == '\0') {
        return name;
    }
    const std::wstring w = widen(name);
    const bool drive_relative = w.size() >= 2u && w[1] == L':' && (w.size() == 2u || !is_sep(w[2]));
    if (w.empty() || (is_absolute_guest_path(w) && !drive_relative)) {
        return name;
    }
    std::vector<std::wstring> parts;
    for (auto& c : split_components(drive_relative ? std::wstring_view(w).substr(2u) : std::wstring_view(w))) {
        if (c == L".") {
            continue;
        }
        if (c == L"..") {
            if (!parts.empty()) {
                parts.pop_back();
            }
            continue;
        }
        parts.push_back(std::move(c));
    }
    std::wstring rooted(kGuestSourceRoot);
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i != 0u) {
            rooted.push_back(L'\\');
        }
        rooted += parts[i];
    }
    storage = narrow(rooted);
    return storage.c_str();
}

void count_compile(BridgeState& st, HRESULT hr) noexcept {
    if (SUCCEEDED(hr)) {
        st.compiles_ok.fetch_add(1u, std::memory_order_relaxed);
    } else {
        st.compiles_failed.fetch_add(1u, std::memory_order_relaxed);
    }
}

// --- Guest ID3DInclude (ADR-055) --------------------------------------------------------------
// With a guest include handler the host compiler calls guest code, which may end the thread
// without unwinding. Such calls run with nothing owning in the bridge frames: no State reference
// (re-acquired afterwards for counting), the source name in a fixed stack buffer, and (for
// D3DCompileFromFile) the source bytes in a host blob held by the bridge (State::hold_ref).

constexpr std::size_t kMaxGuestIncludeSourceName = 1024u;

[[nodiscard]] bool is_guest_include(ID3DInclude* inc) noexcept {
    return inc != nullptr && !is_standard_include(inc);
}

// Copies `name` into `buf` (false if it does not fit).
[[nodiscard]] bool copy_name(std::string_view name, char (&buf)[kMaxGuestIncludeSourceName]) noexcept {
    if (name.size() >= kMaxGuestIncludeSourceName) {
        diag(core::DiagnosticCategory::UnsupportedShaderConstruct, core::ErrorCategory::OutOfBounds, kSubsystemCompiler,
             "shader source name too long for a compile with an application include handler");
        return false;
    }
    std::memcpy(buf, name.data(), name.size());
    buf[name.size()] = '\0';
    return true;
}

// Guest-visible source name for an in-memory compile, in `buf` (or the guest's own string).
[[nodiscard]] HRESULT guest_include_source_name(const char* source_name, LPCVOID src,
                                                char (&buf)[kMaxGuestIncludeSourceName], const char** out) noexcept {
    try {
        std::string storage;
        const char* n = guest_source_name(source_name, src, storage);
        if (n == source_name) {
            *out = source_name;  // Guest memory, unchanged.
            return S_OK;
        }
        if (!copy_name(storage, buf)) {
            return E_INVALIDARG;
        }
        *out = buf;
        return S_OK;
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

void count_compile_after_guest_code(HRESULT hr) noexcept {
    if (std::shared_ptr<BridgeState> again = active_bridge_state(); again != nullptr) {
        count_compile(*again, hr);
    }
}

HRESULT WINAPI pz_D3DCompile2(LPCVOID src, SIZE_T size, LPCSTR source_name, const D3D_SHADER_MACRO* defines,
                              ID3DInclude* include, LPCSTR entry, LPCSTR target, UINT flags1, UINT flags2,
                              UINT secondary_flags, LPCVOID secondary, SIZE_T secondary_size, ID3DBlob** code,
                              ID3DBlob** errors) {
    std::shared_ptr<BridgeState> st = active_bridge_state();
    const HostApi* api = host_api();
    if (st == nullptr || api->compile2 == nullptr) {
        return E_UNEXPECTED;
    }
    if (is_guest_include(include)) {
        char name_buf[kMaxGuestIncludeSourceName];
        const char* name = nullptr;
        if (const HRESULT nr = guest_include_source_name(source_name, src, name_buf, &name); FAILED(nr)) {
            return nr;
        }
        st.reset();
        const HRESULT hr = api->compile2(src, size, name, defines, include, entry, target, flags1, flags2,
                                         secondary_flags, secondary, secondary_size, code, errors);
        count_compile_after_guest_code(hr);
        return hr;
    }
    try {
        std::optional<SandboxedInclude> sandboxed;
        if (is_standard_include(include)) {
            sandboxed.emplace(*st, include_root_for_source(*st, source_name));
            include = &*sandboxed;
        }
        std::string name_storage;
        const HRESULT hr = api->compile2(src, size, guest_source_name(source_name, src, name_storage), defines,
                                         include, entry, target, flags1, flags2, secondary_flags, secondary,
                                         secondary_size, code, errors);
        count_compile(*st, hr);
        return hr;
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

HRESULT WINAPI pz_D3DCompile(LPCVOID src, SIZE_T size, LPCSTR source_name, const D3D_SHADER_MACRO* defines,
                             ID3DInclude* include, LPCSTR entry, LPCSTR target, UINT flags1, UINT flags2,
                             ID3DBlob** code, ID3DBlob** errors) {
    std::shared_ptr<BridgeState> st = active_bridge_state();
    const HostApi* api = host_api();
    if (st == nullptr || api->compile == nullptr) {
        return E_UNEXPECTED;
    }
    if (is_guest_include(include)) {
        char name_buf[kMaxGuestIncludeSourceName];
        const char* name = nullptr;
        if (const HRESULT nr = guest_include_source_name(source_name, src, name_buf, &name); FAILED(nr)) {
            return nr;
        }
        st.reset();
        const HRESULT hr = api->compile(src, size, name, defines, include, entry, target, flags1, flags2, code, errors);
        count_compile_after_guest_code(hr);
        return hr;
    }
    try {
        std::optional<SandboxedInclude> sandboxed;
        if (is_standard_include(include)) {
            sandboxed.emplace(*st, include_root_for_source(*st, source_name));
            include = &*sandboxed;
        }
        std::string name_storage;
        const HRESULT hr = api->compile(src, size, guest_source_name(source_name, src, name_storage), defines,
                                        include, entry, target, flags1, flags2, code, errors);
        count_compile(*st, hr);
        return hr;
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

HRESULT WINAPI pz_D3DPreprocess(LPCVOID src, SIZE_T size, LPCSTR source_name, const D3D_SHADER_MACRO* defines,
                                ID3DInclude* include, ID3DBlob** text, ID3DBlob** errors) {
    std::shared_ptr<BridgeState> st = active_bridge_state();
    const HostApi* api = host_api();
    if (st == nullptr || api->preprocess == nullptr) {
        return E_UNEXPECTED;
    }
    if (is_guest_include(include)) {
        char name_buf[kMaxGuestIncludeSourceName];
        const char* name = nullptr;
        if (const HRESULT nr = guest_include_source_name(source_name, src, name_buf, &name); FAILED(nr)) {
            return nr;
        }
        st.reset();
        return api->preprocess(src, size, name, defines, include, text, errors);
    }
    try {
        std::optional<SandboxedInclude> sandboxed;
        if (is_standard_include(include)) {
            sandboxed.emplace(*st, include_root_for_source(*st, source_name));
            include = &*sandboxed;
        }
        std::string name_storage;
        return api->preprocess(src, size, guest_source_name(source_name, src, name_storage), defines, include, text,
                               errors);
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

HRESULT WINAPI pz_D3DCompileFromFile(LPCWSTR file_name, const D3D_SHADER_MACRO* defines, ID3DInclude* include,
                                     LPCSTR entry, LPCSTR target, UINT flags1, UINT flags2, ID3DBlob** code,
                                     ID3DBlob** errors) {
    if (code != nullptr) *code = nullptr;
    if (errors != nullptr) *errors = nullptr;
    std::shared_ptr<BridgeState> st = active_bridge_state();
    const HostApi* api = host_api();
    if (st == nullptr || api->compile2 == nullptr) {
        return E_UNEXPECTED;
    }
    if (file_name == nullptr) {
        return E_INVALIDARG;
    }
    if (is_guest_include(include)) {
        if (api->create_blob == nullptr) {
            return E_UNEXPECTED;
        }
        char name_buf[kMaxGuestIncludeSourceName];
        ID3DBlob* blob = nullptr;
        {
            // Every heap object of this block is gone before the host compiler runs guest code.
            try {
                LoadedFile src{};
                const HRESULT load = load_guest_file(*st, file_name, st->cfg.max_shader_source_bytes, src);
                if (FAILED(load)) {
                    st->compiles_failed.fetch_add(1u, std::memory_order_relaxed);
                    return load;
                }
                const std::wstring_view given(file_name);
                const std::string source_name = is_absolute_guest_path(given)
                                                    ? narrow(given)
                                                    : narrow(std::wstring(kGuestSourceRoot) + src.package_relative);
                if (!copy_name(source_name, name_buf)) {
                    return E_INVALIDARG;
                }
                const HRESULT br = api->create_blob(src.bytes.empty() ? 1u : src.bytes.size(), &blob);
                if (FAILED(br) || blob == nullptr) {
                    return FAILED(br) ? br : E_OUTOFMEMORY;
                }
                if (!src.bytes.empty()) {
                    std::memcpy(blob->GetBufferPointer(), src.bytes.data(), src.bytes.size());
                } else {
                    *static_cast<char*>(blob->GetBufferPointer()) = '\n';  // Empty source.
                }
            } catch (...) {
                if (blob != nullptr) {
                    blob->Release();
                }
                return E_OUTOFMEMORY;
            }
        }
        const SIZE_T bytes = blob->GetBufferSize();
        const void* data = blob->GetBufferPointer();
        const std::uintptr_t marker = reinterpret_cast<std::uintptr_t>(_AddressOfReturnAddress());
        BridgeState* const holder = st.get();
        if (!holder->hold_ref(blob, marker)) {  // The bridge owns the blob across the call.
            return E_OUTOFMEMORY;
        }
        st.reset();
        const HRESULT hr = api->compile2(data, bytes, name_buf, defines, include, entry, target, flags1, flags2, 0u,
                                         nullptr, 0u, code, errors);
        if (std::shared_ptr<BridgeState> again = active_bridge_state(); again != nullptr) {
            if (again.get() == holder) {
                (void)again->drop_ref(blob, marker);
            }
            count_compile(*again, hr);
        }
        return hr;
    }
    try {
        LoadedFile src{};
        const HRESULT load = load_guest_file(*st, file_name, st->cfg.max_shader_source_bytes, src);
        if (FAILED(load)) {
            st->compiles_failed.fetch_add(1u, std::memory_order_relaxed);
            return load;
        }
        std::optional<SandboxedInclude> sandboxed;
        if (is_standard_include(include)) {
            sandboxed.emplace(*st, src.dir);
            include = &*sandboxed;
        }
        // Diagnostics name a guest path, never a host path: an absolute guest path is passed as
        // given; a relative one is named under a virtual UNC package root (see kGuestSourceRoot).
        const std::wstring_view given(file_name);
        const std::string source_name = is_absolute_guest_path(given)
                                            ? narrow(given)
                                            : narrow(std::wstring(kGuestSourceRoot) + src.package_relative);
        const HRESULT hr = api->compile2(src.bytes.data(), src.bytes.size(), source_name.c_str(), defines, include,
                                         entry, target, flags1, flags2, 0u, nullptr, 0u, code, errors);
        count_compile(*st, hr);
        return hr;
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

HRESULT WINAPI pz_D3DReadFileToBlob(LPCWSTR file_name, ID3DBlob** contents) {
    if (contents == nullptr || file_name == nullptr) {
        return E_INVALIDARG;
    }
    *contents = nullptr;
    std::shared_ptr<BridgeState> st = active_bridge_state();
    const HostApi* api = host_api();
    if (st == nullptr || api->create_blob == nullptr) {
        return E_UNEXPECTED;
    }
    try {
        LoadedFile f{};
        const HRESULT load = load_guest_file(*st, file_name, st->cfg.max_shader_source_bytes, f);
        if (FAILED(load)) {
            return load;
        }
        ID3DBlob* blob = nullptr;
        const HRESULT hr = api->create_blob(f.bytes.size(), &blob);
        if (FAILED(hr) || blob == nullptr) {
            return FAILED(hr) ? hr : E_OUTOFMEMORY;
        }
        if (!f.bytes.empty()) {
            std::memcpy(blob->GetBufferPointer(), f.bytes.data(), f.bytes.size());
        }
        *contents = blob;
        return S_OK;
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

#define PZ_ASSERT_PROTO(fn) static_assert(std::is_same_v<decltype(&pz_##fn), decltype(&::fn)>, #fn)
PZ_ASSERT_PROTO(D3DCompile);
PZ_ASSERT_PROTO(D3DCompile2);
PZ_ASSERT_PROTO(D3DPreprocess);
PZ_ASSERT_PROTO(D3DCompileFromFile);
PZ_ASSERT_PROTO(D3DReadFileToBlob);
#undef PZ_ASSERT_PROTO

}  // namespace

void* compiler_entry(std::string_view name) noexcept {
    if (name == "D3DCompile") return reinterpret_cast<void*>(&pz_D3DCompile);
    if (name == "D3DCompile2") return reinterpret_cast<void*>(&pz_D3DCompile2);
    if (name == "D3DCompileFromFile") return reinterpret_cast<void*>(&pz_D3DCompileFromFile);
    if (name == "D3DPreprocess") return reinterpret_cast<void*>(&pz_D3DPreprocess);
    if (name == "D3DReadFileToBlob") return reinterpret_cast<void*>(&pz_D3DReadFileToBlob);
    return nullptr;
}

}  // namespace pz::abi::dxgi_detail
