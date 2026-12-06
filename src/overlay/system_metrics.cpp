// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/overlay/system_metrics.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <dxgi1_4.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <psapi.h>
#include <wrl/client.h>

namespace pz::overlay {

namespace {

constexpr std::string_view kNoVendorSource = "no vendor source wired";

std::uint64_t filetime_to_u64(const FILETIME& ft) noexcept {
    return (static_cast<std::uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

std::string luid_token(std::uint64_t luid) {
    // Instance names look like "pid_1234_luid_0x00000000_0x0000D8E5_phys_0_eng_0_engtype_3D".
    char buf[64];
    std::snprintf(buf, sizeof(buf), "luid_0x%08x_0x%08x", static_cast<unsigned>(luid >> 32),
                  static_cast<unsigned>(luid & 0xFFFFFFFFu));
    return buf;
}

std::string to_lower_narrow(const wchar_t* w) {
    std::string out;
    for (; *w != 0; ++w) {
        out.push_back(*w < 128 ? static_cast<char>(std::tolower(static_cast<unsigned char>(*w))) : '?');
    }
    return out;
}

}  // namespace

struct SystemMetricsSampler::Impl {
    SystemMetricsConfig config;
    mutable std::mutex mutex;
    SystemMetricsSnapshot published{};
    std::condition_variable cv;
    bool stop{false};
    std::thread thread;

    // --- sampler-thread state ---------------------------------------------------------------
    Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter;
    std::uint64_t adapter_luid{0};
    bool have_adapter{false};
    std::string adapter_reason{"no hardware DXGI adapter found"};

    PDH_HQUERY pdh_query{nullptr};
    PDH_HCOUNTER pdh_counter{nullptr};
    bool pdh_ok{false};
    std::string pdh_reason{"PDH GPU Engine counter not opened"};
    std::vector<std::byte> pdh_buffer;
    std::string luid_filter;

    bool have_prev_cpu{false};
    std::uint64_t prev_idle{0};
    std::uint64_t prev_kernel{0};
    std::uint64_t prev_user{0};
    std::uint64_t prev_proc_cpu{0};
    std::uint64_t prev_wall_100ns{0};
    DWORD logical_cpus{1};

    explicit Impl(const SystemMetricsConfig& cfg) : config(cfg) {
        SYSTEM_INFO si{};
        GetSystemInfo(&si);
        logical_cpus = std::max<DWORD>(1, si.dwNumberOfProcessors);
        thread = std::thread([this] { run(); });
    }

    ~Impl() {
        {
            std::lock_guard lock(mutex);
            stop = true;
        }
        cv.notify_all();
        if (thread.joinable()) {
            thread.join();
        }
    }

    void open_adapter() {
        Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
            adapter_reason = "CreateDXGIFactory1 failed";
            return;
        }
        Microsoft::WRL::ComPtr<IDXGIAdapter1> found;
        if (config.adapter_luid.has_value()) {
            LUID l{};
            l.LowPart = static_cast<DWORD>(*config.adapter_luid & 0xFFFFFFFFu);
            l.HighPart = static_cast<LONG>(*config.adapter_luid >> 32);
            if (FAILED(factory->EnumAdapterByLuid(l, IID_PPV_ARGS(&found)))) {
                adapter_reason = "requested adapter LUID not found";
                return;
            }
        } else {
            for (UINT i = 0;; ++i) {
                Microsoft::WRL::ComPtr<IDXGIAdapter1> a;
                if (factory->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) {
                    break;
                }
                DXGI_ADAPTER_DESC1 d{};
                if (SUCCEEDED(a->GetDesc1(&d)) && (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) {
                    found = a;
                    break;
                }
            }
        }
        if (!found) {
            return;
        }
        DXGI_ADAPTER_DESC1 d{};
        if (FAILED(found->GetDesc1(&d)) || FAILED(found.As(&adapter))) {
            adapter_reason = "IDXGIAdapter3 not supported";
            return;
        }
        adapter_luid = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(d.AdapterLuid.HighPart)) << 32) |
                       d.AdapterLuid.LowPart;
        have_adapter = true;
        luid_filter = luid_token(adapter_luid);
    }

    void open_pdh() {
        if (PdhOpenQueryW(nullptr, 0, &pdh_query) != ERROR_SUCCESS) {
            pdh_reason = "PdhOpenQuery failed";
            pdh_query = nullptr;
            return;
        }
        const PDH_STATUS st = PdhAddEnglishCounterW(
            pdh_query, L"\\GPU Engine(*)\\Utilization Percentage", 0, &pdh_counter);
        if (st != ERROR_SUCCESS) {
            pdh_reason = "GPU Engine performance counters not present on this system";
            PdhCloseQuery(pdh_query);
            pdh_query = nullptr;
            return;
        }
        PdhCollectQueryData(pdh_query);  // first sample only primes the rate counters
        pdh_ok = true;
        pdh_reason = "waiting for the second PDH sample";
    }

    void close_pdh() {
        if (pdh_query != nullptr) {
            PdhCloseQuery(pdh_query);
            pdh_query = nullptr;
        }
    }

    void sample_gpu(SystemMetricsSnapshot& s) {
        if (!pdh_ok) {
            s.gpu_utilization_percent = {0.0, false, "GPU Engine performance counters not present on this system"};
            return;
        }
        if (!have_adapter) {
            s.gpu_utilization_percent = {0.0, false, "adapter LUID unknown, cannot select GPU Engine instances"};
            return;
        }
        if (PdhCollectQueryData(pdh_query) != ERROR_SUCCESS) {
            s.gpu_utilization_percent = {0.0, false, "PdhCollectQueryData failed"};
            return;
        }
        DWORD bytes = 0;
        DWORD items = 0;
        PDH_STATUS st = PdhGetFormattedCounterArrayW(pdh_counter, PDH_FMT_DOUBLE, &bytes, &items, nullptr);
        if (st != static_cast<PDH_STATUS>(PDH_MORE_DATA)) {
            s.gpu_utilization_percent = {0.0, false, "no GPU Engine instances reported"};
            return;
        }
        pdh_buffer.resize(bytes);
        auto* arr = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(pdh_buffer.data());
        st = PdhGetFormattedCounterArrayW(pdh_counter, PDH_FMT_DOUBLE, &bytes, &items, arr);
        if (st != ERROR_SUCCESS) {
            s.gpu_utilization_percent = {0.0, false, "waiting for the second PDH sample"};
            return;
        }
        // Utilization of an engine type = sum over all processes on this adapter; the GPU
        // utilization is the busiest engine type (what Task Manager shows per engine).
        std::vector<std::pair<std::string, double>> per_type;
        bool matched = false;
        for (DWORD i = 0; i < items; ++i) {
            if (arr[i].FmtValue.CStatus != PDH_CSTATUS_VALID_DATA &&
                arr[i].FmtValue.CStatus != PDH_CSTATUS_NEW_DATA) {
                continue;
            }
            const std::string name = to_lower_narrow(arr[i].szName);
            if (name.find(luid_filter) == std::string::npos) {
                continue;
            }
            const auto pos = name.find("engtype_");
            if (pos == std::string::npos) {
                continue;
            }
            matched = true;
            const std::string type = name.substr(pos + 8);
            auto it = std::find_if(per_type.begin(), per_type.end(),
                                   [&](const auto& p) { return p.first == type; });
            if (it == per_type.end()) {
                per_type.emplace_back(type, arr[i].FmtValue.doubleValue);
            } else {
                it->second += arr[i].FmtValue.doubleValue;
            }
        }
        if (!matched) {
            s.gpu_utilization_percent = {0.0, false, "no GPU Engine instance matches the adapter"};
            return;
        }
        double best = 0.0;
        for (const auto& p : per_type) {
            best = std::max(best, p.second);
        }
        s.gpu_utilization_percent = {std::clamp(best, 0.0, 100.0), true,
                                     "PDH \\GPU Engine(*)\\Utilization Percentage (busiest engine)"};
    }

    void sample_vram(SystemMetricsSnapshot& s) {
        if (!have_adapter) {
            s.vram_usage_bytes = {0, false, "no hardware DXGI adapter found"};
            s.vram_budget_bytes = s.vram_usage_bytes;
            return;
        }
        DXGI_QUERY_VIDEO_MEMORY_INFO info{};
        if (FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
            s.vram_usage_bytes = {0, false, "QueryVideoMemoryInfo failed"};
            s.vram_budget_bytes = s.vram_usage_bytes;
            return;
        }
        constexpr std::string_view src = "IDXGIAdapter3::QueryVideoMemoryInfo (local segment)";
        s.vram_usage_bytes = {info.CurrentUsage, true, src};
        s.vram_budget_bytes = {info.Budget, true, src};
    }

    void sample_memory(SystemMetricsSnapshot& s) {
        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof(ms);
        if (GlobalMemoryStatusEx(&ms) != 0) {
            constexpr std::string_view src = "GlobalMemoryStatusEx";
            s.ram_total_bytes = {ms.ullTotalPhys, true, src};
            s.ram_used_bytes = {ms.ullTotalPhys - ms.ullAvailPhys, true, src};
        } else {
            s.ram_total_bytes = {0, false, "GlobalMemoryStatusEx failed"};
            s.ram_used_bytes = s.ram_total_bytes;
        }
        PROCESS_MEMORY_COUNTERS_EX pmc{};
        pmc.cb = sizeof(pmc);
        if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
                                 sizeof(pmc)) != 0) {
            constexpr std::string_view src = "GetProcessMemoryInfo";
            s.process_working_set_bytes = {pmc.WorkingSetSize, true, src};
            s.process_commit_bytes = {pmc.PrivateUsage, true, src};
        } else {
            s.process_working_set_bytes = {0, false, "GetProcessMemoryInfo failed"};
            s.process_commit_bytes = s.process_working_set_bytes;
        }
    }

    void sample_cpu(SystemMetricsSnapshot& s) {
        FILETIME idle{}, kernel{}, user{}, create{}, exit_t{}, pk{}, pu{};
        FILETIME now_ft{};
        GetSystemTimeAsFileTime(&now_ft);
        const bool ok_sys = GetSystemTimes(&idle, &kernel, &user) != 0;
        const bool ok_proc = GetProcessTimes(GetCurrentProcess(), &create, &exit_t, &pk, &pu) != 0;
        if (!ok_sys || !ok_proc) {
            s.cpu_utilization_percent = {0.0, false, "GetSystemTimes / GetProcessTimes failed"};
            s.process_cpu_percent = s.cpu_utilization_percent;
            return;
        }
        const std::uint64_t i = filetime_to_u64(idle);
        const std::uint64_t k = filetime_to_u64(kernel);  // includes idle time
        const std::uint64_t u = filetime_to_u64(user);
        const std::uint64_t p = filetime_to_u64(pk) + filetime_to_u64(pu);
        const std::uint64_t wall = filetime_to_u64(now_ft);
        if (!have_prev_cpu) {
            have_prev_cpu = true;
            s.cpu_utilization_percent = {0.0, false, "waiting for the second sample"};
            s.process_cpu_percent = s.cpu_utilization_percent;
        } else {
            const std::uint64_t d_total = (k - prev_kernel) + (u - prev_user);
            const std::uint64_t d_idle = i - prev_idle;
            if (d_total > 0) {
                const double busy = static_cast<double>(d_total - std::min(d_total, d_idle));
                s.cpu_utilization_percent = {std::clamp(100.0 * busy / static_cast<double>(d_total), 0.0, 100.0),
                                             true, "GetSystemTimes (all logical processors)"};
            } else {
                s.cpu_utilization_percent = {0.0, false, "no CPU time elapsed between samples"};
            }
            const std::uint64_t d_wall = wall - prev_wall_100ns;
            if (d_wall > 0) {
                const double share = 100.0 * static_cast<double>(p - prev_proc_cpu) /
                                     (static_cast<double>(d_wall) * static_cast<double>(logical_cpus));
                s.process_cpu_percent = {std::clamp(share, 0.0, 100.0), true,
                                         "GetProcessTimes (share of total CPU capacity)"};
            } else {
                s.process_cpu_percent = {0.0, false, "no wall time elapsed between samples"};
            }
        }
        prev_idle = i;
        prev_kernel = k;
        prev_user = u;
        prev_proc_cpu = p;
        prev_wall_100ns = wall;
    }

    void sample_once(std::uint64_t sequence) {
        SystemMetricsSnapshot s{};
        s.sequence = sequence;
        sample_vram(s);
        sample_memory(s);
        sample_cpu(s);
        sample_gpu(s);
        s.gpu_temperature_c = {0.0, false, kNoVendorSource};
        s.cpu_temperature_c = {0.0, false, kNoVendorSource};
        s.power_draw_w = {0.0, false, kNoVendorSource};
        s.fan_rpm = {0.0, false, kNoVendorSource};
        std::lock_guard lock(mutex);
        published = s;
    }

    void run() {
        open_adapter();
        open_pdh();
        const double hz = config.sample_hz > 0.0 ? config.sample_hz : 2.0;
        const auto period = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(1.0 / hz));
        std::uint64_t seq = 0;
        auto next = std::chrono::steady_clock::now();
        for (;;) {
            sample_once(++seq);
            next += period;
            std::unique_lock lock(mutex);
            if (cv.wait_until(lock, next, [this] { return stop; })) {
                break;
            }
        }
        close_pdh();
    }
};

SystemMetricsSampler::SystemMetricsSampler(const SystemMetricsConfig& config)
    : impl_(std::make_unique<Impl>(config)) {}

SystemMetricsSampler::~SystemMetricsSampler() = default;

SystemMetricsSnapshot SystemMetricsSampler::snapshot() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->published;
}

}  // namespace pz::overlay
