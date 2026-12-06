// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/app/independent_app_audit.hpp"

#include <Windows.h>

#include <charconv>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <string_view>

#include "pz/core/compatibility_diagnostics.hpp"
#include "pz/exec/execution_engine.hpp"
#include "pz/exec/module_loader.hpp"
#include "pz/exec/unwind_registry.hpp"
#include "pz/kernel/kernel_runtime.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/physical_memory.hpp"
#include "pz/services/system_services.hpp"

namespace pz::app {
namespace {

[[nodiscard]] std::uint64_t fnv1a_bytes(const std::vector<std::byte>& bytes) noexcept {
    std::uint64_t h = 14695981039346656037ULL;
    for (const std::byte b : bytes) {
        h ^= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(b));
        h *= 1099511628211ULL;
    }
    return h;
}

[[nodiscard]] std::string json_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8u);
    for (const char ch : s) {
        if (ch == '\\') {
            out += "\\\\";
        } else if (ch == '"') {
            out += "\\\"";
        } else if (ch == '\n') {
            out += "\\n";
        } else if (ch == '\r') {
            out += "\\r";
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

[[nodiscard]] std::string hex_u64(std::uint64_t v) {
    std::ostringstream oss;
    oss << "0x" << std::hex << std::uppercase << v;
    return oss.str();
}

[[nodiscard]] bool equals_ascii_nocase(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        const auto lower = [](char c) noexcept {
            return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
        };
        if (lower(a[i]) != lower(b[i])) {
            return false;
        }
    }
    return true;
}
}  // namespace

core::Result<PeAuditReport> IndependentBinaryAuditor::audit_host_binary_readonly(
    const std::filesystem::path& exe_path,
    exec::Win32ShimContext& shim_ctx,
    bool emit_diagnostics) noexcept {
    PeAuditReport rep{};
    rep.binary_path = exe_path;

    std::ifstream ifs(exe_path, std::ios::binary | std::ios::in | std::ios::ate);
    if (!ifs.is_open()) {
        rep.failure_reason = "Failed to open binary read-only";
        return std::unexpected(core::Error::make(core::ErrorCategory::PlatformWin32, "Cannot open binary read-only"));
    }
    const auto sz = ifs.tellg();
    if (sz <= 0) {
        rep.failure_reason = "Binary is empty";
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidArgument, "Empty binary"));
    }
    std::vector<std::byte> bytes(static_cast<std::size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    ifs.read(reinterpret_cast<char*>(bytes.data()), sz);
    ifs.close();

    rep.readable = true;
    rep.file_size_bytes = static_cast<std::uint64_t>(bytes.size());
    rep.fnv1a64_digest = fnv1a_bytes(bytes);

    auto parsed_res = exec::parse_pe_image(bytes);
    if (!parsed_res.has_value()) {
        rep.failure_reason = std::string(parsed_res.error().message);
        return std::unexpected(parsed_res.error());
    }
    const auto& pe = *parsed_res;
    rep.pe_parsed = true;
    rep.preferred_image_base = pe.preferred_image_base;
    rep.size_of_image = pe.size_of_image;
    rep.entry_point_rva = pe.entry_point_rva.value;
    rep.subsystem = pe.subsystem;
    rep.dll_characteristics = pe.dll_characteristics;
    rep.has_cfg = pe.load_config.present && (pe.load_config.guard_flags != 0u);
    rep.guard_flags = pe.load_config.guard_flags;
    rep.section_count = static_cast<std::uint32_t>(pe.sections.size());
    rep.pdata_function_count = static_cast<std::uint32_t>(pe.runtime_functions.size());
    rep.has_tls = pe.tls.present;
    rep.has_delay_imports = !pe.delay_imports.empty();

    exec::HostImportRegistry probe_imports{};
    (void)shim_ctx.register_into(probe_imports);

    auto audit_mod_list = [&](const auto& mods, bool is_delay) {
        for (const auto& mod : mods) {
            AuditedImportModuleSummary ms{};
            ms.module_name = mod.module_name;
            ms.is_delay_import = is_delay;
            ms.total_symbols = static_cast<std::uint32_t>(mod.symbols.size());
            ++rep.total_import_modules;
            rep.total_import_symbols += ms.total_symbols;

            for (const auto& sym : mod.symbols) {
                const std::string sym_label = sym.by_ordinal
                    ? ("#" + std::to_string(sym.ordinal))
                    : sym.name;
                const auto resolved = sym.by_ordinal
                    ? core::Result<core::HostVirtAddr>(std::unexpected(
                          core::Error::make(core::ErrorCategory::InvalidArgument, "Ordinal import")))
                    : probe_imports.resolve(mod.module_name, sym.name);
                if (resolved.has_value()) {
                    ++ms.resolved_symbols;
                    ++rep.resolved_symbol_count;
                } else {
                    ++ms.unresolved_symbols;
                    ++rep.unresolved_symbol_count;
                    if (ms.sample_unresolved.size() < 8u) {
                        ms.sample_unresolved.push_back(sym_label);
                    }
                }
            }

            if (emit_diagnostics && ms.unresolved_symbols > 0u) {
                core::CompatibilityDiagnostics::instance().record(
                    core::DiagnosticCategory::UnresolvedImportSymbol,
                    core::ErrorCategory::UnsupportedFeature,
                    "IndependentBinaryAuditor",
                    mod.module_name + ": " + std::to_string(ms.unresolved_symbols) +
                        " unresolved symbol(s)",
                    rep.entry_point_rva);
            }
            rep.import_modules.push_back(std::move(ms));
        }
    };

    audit_mod_list(pe.imports, false);
    audit_mod_list(pe.delay_imports, true);
    return rep;
}

core::Status IndependentBinaryAuditor::export_audit_json(
    const std::vector<PeAuditReport>& reports,
    const std::filesystem::path& out_path) noexcept {
    std::error_code ec;
    if (out_path.has_parent_path()) {
        std::filesystem::create_directories(out_path.parent_path(), ec);
    }
    std::ofstream ofs(out_path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        return std::unexpected(core::Error::make(core::ErrorCategory::PlatformWin32, "Failed to open audit JSON output"));
    }

    ofs << "{\n  \"audited_binaries\": [\n";
    for (std::size_t ri = 0; ri < reports.size(); ++ri) {
        const auto& r = reports[ri];
        ofs << "    {\n";
        ofs << "      \"binary_path\": \"" << json_escape(r.binary_path.string()) << "\",\n";
        ofs << "      \"readable\": " << (r.readable ? "true" : "false") << ",\n";
        ofs << "      \"pe_parsed\": " << (r.pe_parsed ? "true" : "false") << ",\n";
        ofs << "      \"file_size_bytes\": " << r.file_size_bytes << ",\n";
        ofs << "      \"fnv1a64_digest\": \"" << hex_u64(r.fnv1a64_digest) << "\",\n";
        ofs << "      \"preferred_image_base\": \"" << hex_u64(r.preferred_image_base) << "\",\n";
        ofs << "      \"size_of_image\": " << r.size_of_image << ",\n";
        ofs << "      \"entry_point_rva\": \"" << hex_u64(r.entry_point_rva) << "\",\n";
        ofs << "      \"subsystem\": " << r.subsystem << ",\n";
        ofs << "      \"dll_characteristics\": \"" << hex_u64(r.dll_characteristics) << "\",\n";
        ofs << "      \"has_cfg\": " << (r.has_cfg ? "true" : "false") << ",\n";
        ofs << "      \"guard_flags\": \"" << hex_u64(r.guard_flags) << "\",\n";
        ofs << "      \"section_count\": " << r.section_count << ",\n";
        ofs << "      \"pdata_function_count\": " << r.pdata_function_count << ",\n";
        ofs << "      \"has_tls\": " << (r.has_tls ? "true" : "false") << ",\n";
        ofs << "      \"has_delay_imports\": " << (r.has_delay_imports ? "true" : "false") << ",\n";
        ofs << "      \"total_import_modules\": " << r.total_import_modules << ",\n";
        ofs << "      \"total_import_symbols\": " << r.total_import_symbols << ",\n";
        ofs << "      \"resolved_symbol_count\": " << r.resolved_symbol_count << ",\n";
        ofs << "      \"unresolved_symbol_count\": " << r.unresolved_symbol_count << ",\n";
        ofs << "      \"import_modules\": [\n";
        for (std::size_t mi = 0; mi < r.import_modules.size(); ++mi) {
            const auto& m = r.import_modules[mi];
            ofs << "        {\"module\": \"" << json_escape(m.module_name)
                << "\", \"delay_import\": " << (m.is_delay_import ? "true" : "false")
                << ", \"total\": " << m.total_symbols
                << ", \"resolved\": " << m.resolved_symbols
                << ", \"unresolved\": " << m.unresolved_symbols
                << ", \"sample_unresolved\": [";
            for (std::size_t si = 0; si < m.sample_unresolved.size(); ++si) {
                ofs << "\"" << json_escape(m.sample_unresolved[si]) << "\"";
                if (si + 1u < m.sample_unresolved.size()) ofs << ", ";
            }
            ofs << "]}";
            if (mi + 1u < r.import_modules.size()) ofs << ",";
            ofs << "\n";
        }
        ofs << "      ]\n";
        ofs << "    }";
        if (ri + 1u < reports.size()) ofs << ",";
        ofs << "\n";
    }
    ofs << "  ]\n}\n";
    return core::Status{};
}

core::Result<StandaloneD3d12ComparisonResult> IndependentBinaryAuditor::run_standalone_d3d12_comparison(
    const std::filesystem::path& standalone_exe_path) noexcept {
    StandaloneD3d12ComparisonResult res{};
    if (!std::filesystem::exists(standalone_exe_path)) {
        res.detail = "Standalone D3D12 exe not found";
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidArgument, res.detail));
    }

    // 1. Native Windows CreateProcessW execution with stdout pipe capture
    {
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        HANDLE read_pipe = nullptr;
        HANDLE write_pipe = nullptr;
        if (!CreatePipe(&read_pipe, &write_pipe, &sa, 0u)) {
            return std::unexpected(core::Error::make(core::ErrorCategory::PlatformWin32, "CreatePipe failed"));
        }
        SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0u);

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = write_pipe;
        si.hStdError = write_pipe;
        PROCESS_INFORMATION pi{};

        std::wstring cmdline = L"\"" + standalone_exe_path.wstring() + L"\"";
        const BOOL created = CreateProcessW(
            standalone_exe_path.c_str(), cmdline.data(), nullptr, nullptr, TRUE,
            CREATE_NO_WINDOW, nullptr, standalone_exe_path.parent_path().c_str(), &si, &pi);
        CloseHandle(write_pipe);
        if (!created) {
            CloseHandle(read_pipe);
            return std::unexpected(core::Error::make(core::ErrorCategory::PlatformWin32, "CreateProcessW failed"));
        }

        std::string stdout_text;
        char buf[512];
        DWORD bytes_read = 0;
        while (ReadFile(read_pipe, buf, sizeof(buf), &bytes_read, nullptr) && bytes_read > 0u) {
            stdout_text.append(buf, bytes_read);
        }
        CloseHandle(read_pipe);
        WaitForSingleObject(pi.hProcess, 30000u);
        DWORD exit_code = 1;
        GetExitCodeProcess(pi.hProcess, &exit_code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);

        res.native_exit_code = exit_code;
        const auto pos = stdout_text.find("M10_STANDALONE_CHECKSUM=0x");
        if (pos != std::string::npos) {
            const char* hex_start = stdout_text.data() + pos + 26u;
            std::uint64_t parsed = 0;
            const auto fc = std::from_chars(hex_start, stdout_text.data() + stdout_text.size(), parsed, 16);
            if (fc.ec == std::errc{}) {
                res.native_checksum = parsed;
            }
        }
        res.native_succeeded = (exit_code == 0u) && (res.native_checksum != 0ULL);
    }

    // 2. Unmodified binary execution inside Project Zero's ModuleLoader + Win32ShimContext
    {
        auto budget_cfg = memory::MemoryBudgetConfig::series_s_pressure_profile();
        memory::MemoryBudgetTracker budget(budget_cfg);
        memory::PhysicalMemoryManager phys{budget};
        memory::GuestVaConfig va_cfg{};
        va_cfg.mode = memory::AddressingMode::DirectIdentity;
        auto va_res = memory::GuestVaManager::create(va_cfg, budget, phys);
        if (!va_res.has_value()) {
            return std::unexpected(va_res.error());
        }
        exec::UnwindRegistry unwind{};
        exec::ModuleLoader loader{**va_res, phys, unwind};
        exec::ExecutionEngine engine{loader, **va_res};

        kernel::KernelRuntimeConfig kcfg{};
        kcfg.sandbox_root = standalone_exe_path.parent_path();
        auto krt_res = kernel::KernelRuntime::create(kcfg, **va_res, loader, engine);
        if (!krt_res.has_value()) {
            return std::unexpected(krt_res.error());
        }
        services::SystemInfoService sys_info{services::SystemInfoConfig{
            .memory_profile = memory::ConsoleMemoryProfile::SeriesS_7_6GB,
            .title_budget_bytes = 7'600'000'000ULL,
        }};

        exec::Win32ShimDeps deps{};
        deps.va_manager = va_res->get();
        deps.physical_memory = &phys;
        deps.budget_tracker = &budget;
        deps.kernel_runtime = krt_res->get();
        deps.asset_fs = (*krt_res)->filesystem();
        deps.system_info = &sys_info;
        deps.enable_host_d3d12_com_bridge = true;

        auto shim = *exec::Win32ShimContext::create(deps);
        exec::HostImportRegistry imports{};
        if (!shim->register_into(imports).has_value()) {
            res.detail = "Win32ShimContext register_into failed";
            return res;
        }
        exec::Win32ShimContext::ScopedActiveContext active_shim{*shim};

        std::ifstream exe_ifs(standalone_exe_path, std::ios::binary | std::ios::ate);
        if (!exe_ifs.is_open()) {
            res.detail = "Failed to open standalone exe";
            return res;
        }
        const auto exe_sz = exe_ifs.tellg();
        std::vector<std::byte> exe_bytes(static_cast<std::size_t>(exe_sz));
        exe_ifs.seekg(0, std::ios::beg);
        exe_ifs.read(reinterpret_cast<char*>(exe_bytes.data()), exe_sz);

        exec::ModuleLoadOptions mopt{};
        mopt.allow_delay_imports = true;
        mopt.allow_forwarded_exports = true;
        mopt.allow_ordinal_imports = true;
        mopt.allow_static_tls = true;
        auto mod_res = loader.load_module(exe_bytes, imports, mopt);
        if (!mod_res.has_value()) {
            res.detail = "ModuleLoader failed: " + std::string(mod_res.error().message);
            return res;
        }
        const auto mod = *mod_res;
        // The loader binds every import or fails the load, so after a successful load the number
        // of symbols this image imports from d3d12.dll and dxgi.dll is the number bound through
        // the COM bridge.
        res.d3d12_dxgi_resolved_imports = 0;
        if (const auto parsed = exec::parse_pe_image(exe_bytes); parsed.has_value()) {
            const auto count_bridge_imports = [&res](const auto& mods) {
                for (const auto& imp : mods) {
                    if (equals_ascii_nocase(imp.module_name, "d3d12.dll") ||
                        equals_ascii_nocase(imp.module_name, "dxgi.dll")) {
                        res.d3d12_dxgi_resolved_imports += imp.symbols.size();
                    }
                }
            };
            count_bridge_imports(parsed->imports);
            count_bridge_imports(parsed->delay_imports);
        }
        const auto fn_addr = loader.resolve_export(mod, "RunStandaloneD3d12Workload");
        if (!fn_addr.has_value()) {
            res.detail = "RunStandaloneD3d12Workload export not found";
            return res;
        }
        const auto exec_res = engine.invoke<std::uint64_t>(
            mod, core::GuestVirtAddr{fn_addr->value()}, 0x123456789ABCDEF0ULL);
        if (exec_res.has_value()) {
            res.pz_checksum = *exec_res;
            res.pz_succeeded = (res.pz_checksum != 0ULL);
        } else {
            res.detail = "ExecutionEngine invoke failed: " + std::string(exec_res.error().message);
        }
    }

    res.checksums_match = res.native_succeeded && res.pz_succeeded &&
                          (res.native_checksum == res.pz_checksum);
    if (res.checksums_match) {
        res.detail = "Native CreateProcessW and Project Zero ModuleLoader produced bit-identical D3D12 checksum";
    }
    return res;
}

}  // namespace pz::app
