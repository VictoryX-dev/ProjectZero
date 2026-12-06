// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Shared helpers for the pz_m11_gate_tests executable.

#include <Windows.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include "pz/app/app_compat_gate.hpp"
#include "pz/exec/win32_shim_abi.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/physical_memory.hpp"

namespace m11gate {

inline std::filesystem::path windowed_dir() {
    return std::filesystem::path(PZ_M11_WINDOWED_DIR);
}
inline std::filesystem::path windowed_exe() {
    return windowed_dir() / "m11_md_windowed_d3d12_app.exe";
}
inline std::filesystem::path windowed_manifest() {
    return windowed_dir() / "m11_md_windowed_d3d12_app.manifest.json";
}

// pz_app_gate_runner is built into the build tree root, two levels above the payload directory.
inline std::filesystem::path gate_runner_exe() {
    return windowed_dir().parent_path().parent_path() / "pz_app_gate_runner.exe";
}

class TempDir {
public:
    TempDir() {
        static std::atomic<unsigned> counter{0};
        path_ = std::filesystem::temp_directory_path() /
                ("pz_m11_gate_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(counter++));
        std::filesystem::create_directories(path_);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    [[nodiscard]] const std::filesystem::path& path() const { return path_; }

private:
    std::filesystem::path path_;
};

inline std::vector<char> read_all(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::vector<char>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

inline void write_all(const std::filesystem::path& p, const void* data, std::size_t size) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
}

inline void write_all(const std::filesystem::path& p, const std::vector<char>& bytes) {
    write_all(p, bytes.data(), bytes.size());
}

inline void write_text(const std::filesystem::path& p, const std::string& text) {
    write_all(p, text.data(), text.size());
}

// Writes a manifest for the file at `image` with a correct digest. The manifest names the image's
// file name, as gen_manifest.cmake does (G1 requires the name to match, WP-G3 W2B-9a).
inline void write_manifest_for(const std::filesystem::path& image, const std::filesystem::path& manifest) {
    const auto bytes = read_all(image);
    const auto digest = pz::app::sha256_hex(std::as_bytes(std::span<const char>(bytes)));
    write_text(manifest, "{\"name\": \"" + pz::app::path_to_utf8(image.filename()) +
                             "\", \"origin\": \"unit test\", \"license\": \"GPL-3.0-or-later\", "
                             "\"sha256\": \"" + *digest + "\"}");
}

inline bool has_diag(const pz::app::GateResult& r, const std::string& code) {
    for (const auto& d : r.diagnostics) {
        if (d.code == code) {
            return true;
        }
    }
    return false;
}

inline const std::string* find_evidence(const pz::app::GateResult& r, const std::string& key) {
    for (const auto& kv : r.evidence) {
        if (kv.first == key) {
            return &kv.second;
        }
    }
    return nullptr;
}

// Registry populated by the existing Win32 shim, as the runner does (today's real registry).
struct ShimRegistry {
    std::unique_ptr<pz::memory::MemoryBudgetTracker> budget;
    std::unique_ptr<pz::memory::PhysicalMemoryManager> physical;
    std::unique_ptr<pz::memory::GuestVaManager> va;
    std::unique_ptr<pz::exec::Win32ShimContext> shim;
    pz::exec::HostImportRegistry registry;

    ShimRegistry() {
        budget = std::make_unique<pz::memory::MemoryBudgetTracker>(
            pz::memory::MemoryBudgetConfig::series_s_pressure_profile());
        physical = std::make_unique<pz::memory::PhysicalMemoryManager>(*budget);
        pz::memory::GuestVaConfig cfg{};
        va = std::move(*pz::memory::GuestVaManager::create(cfg, *budget, *physical));
        pz::exec::Win32ShimDeps deps{};
        deps.va_manager = va.get();
        deps.physical_memory = physical.get();
        deps.budget_tracker = budget.get();
        deps.enable_host_d3d12_com_bridge = true;
        shim = std::move(*pz::exec::Win32ShimContext::create(deps));
        (void)shim->register_into(registry);
    }
};

// Launches `exe` with `args`, waits up to `timeout_ms`, returns the exit code (or -1 on
// launch failure, -2 on timeout after terminating the child).
inline long run_process(const std::filesystem::path& exe, const std::wstring& args, DWORD timeout_ms,
                        const std::filesystem::path& cwd = {}) {
    std::wstring cmd = L"\"" + exe.wstring() + L"\" " + args;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const std::wstring dir = (cwd.empty() ? exe.parent_path() : cwd).wstring();
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, dir.c_str(), &si, &pi)) {
        return -1;
    }
    long result = -2;
    if (WaitForSingleObject(pi.hProcess, timeout_ms) == WAIT_OBJECT_0) {
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        result = static_cast<long>(code);
    } else {
        TerminateProcess(pi.hProcess, 0xDEAD);
        WaitForSingleObject(pi.hProcess, 5000);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return result;
}

}  // namespace m11gate
