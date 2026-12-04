// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/core/time.hpp"
#include "pz/core/types.hpp"
#include "pz/exec/execution_engine.hpp"
#include "pz/exec/host_imports.hpp"
#include "pz/exec/module_loader.hpp"
#include "pz/exec/unwind_registry.hpp"
#include "pz/kernel/async_io.hpp"
#include "pz/kernel/filesystem.hpp"
#include "pz/kernel/guest_thread.hpp"
#include "pz/kernel/handle_table.hpp"
#include "pz/kernel/kernel_object.hpp"
#include "pz/kernel/kernel_runtime.hpp"
#include "pz/kernel/sync_primitives.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/memory_units.hpp"
#include "pz/memory/physical_memory.hpp"
#include "pz/platform/virtual_memory.hpp"

namespace {

using pz::core::ByteSize;
using pz::core::Duration;
using pz::core::ErrorCategory;
using pz::core::GuestVirtAddr;
using pz::exec::HostImportRegistry;
using pz::kernel::AsyncReadRequest;
using pz::kernel::EventType;
using pz::kernel::GuestHandle;
using pz::kernel::GuestThreadDesc;
using pz::kernel::KernelEvent;
using pz::kernel::KernelMutex;
using pz::kernel::KernelObjectRef;
using pz::kernel::KernelObjectType;
using pz::kernel::KernelRuntime;
using pz::kernel::KernelRuntimeConfig;
using pz::kernel::KernelSemaphore;
using pz::kernel::WaitService;
using pz::kernel::WaitStatus;
using pz::kernel::kAccessAll;
using pz::kernel::kAccessRead;
using pz::kernel::kAccessSynchronize;
using pz::memory::PhysicalBackingDesc;
using pz::memory::VaHandle;
using pz::memory::VaReserveParams;
using pz::memory::binary_kib;
using pz::memory::binary_mib;
using pz::platform::vm::PageAccess;

// Minimal global bridge for synthetic kernel imports used by payload_m4_integrated.dll
struct IntegratedBridge {
    KernelRuntime* runtime{nullptr};
    pz::memory::VaHandle shared_va_handle{};
    pz::core::GuestVirtAddr shared_guest_base{0};
    std::vector<void*> worker_buffers{};
    std::vector<std::uint64_t> reported_fnv{};
    std::vector<std::uint64_t> reported_crc{};
};

IntegratedBridge& bridge() {
    static IntegratedBridge b;
    return b;
}

extern "C" {

int32_t pz_k_event_set_impl(uint64_t handle_val) {
    auto* rt = bridge().runtime;
    if (rt == nullptr) return -1;
    auto ev = rt->handles().resolve_as<KernelEvent>(
        GuestHandle{handle_val}, KernelObjectType::Event, kAccessAll);
    if (!ev.has_value()) return -2;
    (*ev)->set();
    return 0;
}

int32_t pz_k_event_wait_impl(uint64_t handle_val, uint32_t timeout_ms) {
    auto* rt = bridge().runtime;
    if (rt == nullptr) return -1;
    auto ev = rt->handles().resolve_as<KernelEvent>(
        GuestHandle{handle_val}, KernelObjectType::Event, kAccessSynchronize);
    if (!ev.has_value()) return -2;
    auto wr = WaitService::wait_single(
        **ev,
        pz::kernel::GuestThreadManager::current_guest_thread_id().value(),
        Duration{static_cast<std::uint64_t>(timeout_ms) * 1'000'000ULL});
    return (wr.has_value() && wr->status == WaitStatus::Signaled) ? 0 : -3;
}

int32_t pz_k_mutex_lock_impl(uint64_t handle_val, uint32_t timeout_ms) {
    auto* rt = bridge().runtime;
    if (rt == nullptr) return -1;
    auto mtx = rt->handles().resolve_as<KernelMutex>(
        GuestHandle{handle_val}, KernelObjectType::Mutex, kAccessSynchronize);
    if (!mtx.has_value()) return -2;
    auto wr = WaitService::wait_single(
        **mtx,
        pz::kernel::GuestThreadManager::current_guest_thread_id().value(),
        Duration{static_cast<std::uint64_t>(timeout_ms) * 1'000'000ULL});
    return (wr.has_value() &&
            (wr->status == WaitStatus::Signaled || wr->status == WaitStatus::Abandoned))
               ? 0
               : -3;
}

int32_t pz_k_mutex_unlock_impl(uint64_t handle_val) {
    auto* rt = bridge().runtime;
    if (rt == nullptr) return -1;
    auto mtx = rt->handles().resolve_as<KernelMutex>(
        GuestHandle{handle_val}, KernelObjectType::Mutex, kAccessAll);
    if (!mtx.has_value()) return -2;
    return (*mtx)->release_mutex(
               pz::kernel::GuestThreadManager::current_guest_thread_id().value())
                   .has_value()
               ? 0
               : -3;
}

int32_t pz_k_sem_wait_impl(uint64_t handle_val, uint32_t timeout_ms) {
    auto* rt = bridge().runtime;
    if (rt == nullptr) return -1;
    auto sem = rt->handles().resolve_as<KernelSemaphore>(
        GuestHandle{handle_val}, KernelObjectType::Semaphore, kAccessSynchronize);
    if (!sem.has_value()) return -2;
    auto wr = WaitService::wait_single(
        **sem,
        pz::kernel::GuestThreadManager::current_guest_thread_id().value(),
        Duration{static_cast<std::uint64_t>(timeout_ms) * 1'000'000ULL});
    return (wr.has_value() && wr->status == WaitStatus::Signaled) ? 0 : -3;
}

int32_t pz_k_sem_release_impl(uint64_t handle_val, uint32_t count) {
    auto* rt = bridge().runtime;
    if (rt == nullptr) return -1;
    auto sem = rt->handles().resolve_as<KernelSemaphore>(
        GuestHandle{handle_val}, KernelObjectType::Semaphore, kAccessAll);
    if (!sem.has_value()) return -2;
    return (*sem)->release_semaphore(count).has_value() ? 0 : -3;
}

void* pz_k_get_shared_buffer_impl(uint32_t worker_idx) {
    if (worker_idx >= bridge().worker_buffers.size()) return nullptr;
    return bridge().worker_buffers[worker_idx];
}

void pz_k_report_checksum_impl(uint32_t worker_idx, uint64_t fnv1a, uint64_t crc64) {
    if (worker_idx < bridge().reported_fnv.size()) {
        bridge().reported_fnv[worker_idx] = fnv1a;
        bridge().reported_crc[worker_idx] = crc64;
    }
}

uint64_t pz_k_async_read_and_wait_impl(
    uint64_t file_handle,
    uint64_t offset,
    uint64_t byte_count,
    void* dest_buf) {
    auto* rt = bridge().runtime;
    if (rt == nullptr || dest_buf == nullptr) return 0ULL;
    const auto dest_addr = reinterpret_cast<std::uintptr_t>(dest_buf);

    auto ev = KernelObjectRef<KernelEvent>(new KernelEvent(EventType::ManualReset, false));
    auto ev_h_res = rt->handles().insert(ev, kAccessAll);
    if (!ev_h_res.has_value()) return 0ULL;
    const GuestHandle ev_h = *ev_h_res;

    AsyncReadRequest req;
    req.file_handle = GuestHandle{file_handle};
    req.dest_va_handle = bridge().shared_va_handle;
    req.dest_guest_addr = GuestVirtAddr{dest_addr};
    req.byte_count = ByteSize{byte_count};
    req.file_offset = offset;
    req.completion_event = ev_h;

    auto id_res = rt->async_io().submit_read(std::move(req));
    if (!id_res.has_value()) {
        (void)rt->handles().close(ev_h);
        return 0ULL;
    }

    (void)WaitService::wait_single(
        *ev,
        pz::kernel::GuestThreadManager::current_guest_thread_id().value(),
        Duration{5'000'000'000ULL});

    const auto comp = rt->async_io().query_completion(*id_res);
    (void)rt->async_io().acknowledge_and_reclaim(*id_res);
    (void)rt->handles().close(ev_h);
    return (comp.has_value() && comp->status.has_value()) ? comp->bytes_transferred : 0ULL;
}

}  // extern "C"

int run_noncooperative_child_case() {
    const auto temp_root = std::filesystem::temp_directory_path() /
                           ("pz_m4_stranded_" + std::to_string(GetCurrentProcessId()));
    std::filesystem::create_directories(temp_root);

    pz::memory::MemoryBudgetTracker budget{pz::memory::MemoryBudgetConfig::series_x_configurable()};
    pz::memory::PhysicalMemoryManager phys{budget};
    pz::memory::GuestVaConfig va_cfg;
    va_cfg.aperture_size = binary_mib(16);
    va_cfg.mode = pz::memory::AddressingMode::DirectIdentity;
    va_cfg.partition_count = 4;
    auto va = *pz::memory::GuestVaManager::create(va_cfg, budget, phys);
    pz::exec::UnwindRegistry unwind;
    pz::exec::ModuleLoader loader{*va, phys, unwind};
    pz::exec::ExecutionEngine engine{loader, *va};

    KernelRuntimeConfig cfg;
    cfg.sandbox_root = temp_root;
    auto rt_res = KernelRuntime::create(cfg, *va, loader, engine);
    if (!rt_res.has_value()) return 10;
    auto& rt = *rt_res;
    bridge().runtime = rt.get();

    HostImportRegistry imports;
    (void)imports.register_typed("pz_guest_imports.dll", "pz_k_event_set", &pz_k_event_set_impl);
    (void)imports.register_typed("pz_guest_imports.dll", "pz_k_event_wait", &pz_k_event_wait_impl);
    (void)imports.register_typed("pz_guest_imports.dll", "pz_k_mutex_lock", &pz_k_mutex_lock_impl);
    (void)imports.register_typed("pz_guest_imports.dll", "pz_k_mutex_unlock", &pz_k_mutex_unlock_impl);
    (void)imports.register_typed("pz_guest_imports.dll", "pz_k_sem_wait", &pz_k_sem_wait_impl);
    (void)imports.register_typed("pz_guest_imports.dll", "pz_k_sem_release", &pz_k_sem_release_impl);
    (void)imports.register_typed("pz_guest_imports.dll", "pz_k_async_read_and_wait", &pz_k_async_read_and_wait_impl);
    (void)imports.register_typed("pz_guest_imports.dll", "pz_k_get_shared_buffer", &pz_k_get_shared_buffer_impl);
    (void)imports.register_typed("pz_guest_imports.dll", "pz_k_report_checksum", &pz_k_report_checksum_impl);

    const auto mod_path = std::filesystem::path(PZ_PAYLOAD_DIR) / "payload_m4_integrated.dll";
    std::ifstream file(mod_path, std::ios::binary | std::ios::ate);
    if (!file.is_open()) return 11;
    std::vector<std::byte> bytes(static_cast<std::size_t>(file.tellg()));
    file.seekg(0, std::ios::beg);
    file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));

    auto mod = loader.load_module(bytes, imports);
    if (!mod.has_value()) return 12;
    auto spin_fn = loader.resolve_export(*mod, "pz_m4_noncooperative_spin");
    if (!spin_fn.has_value()) return 13;

    auto ready_ev = KernelObjectRef<KernelEvent>(new KernelEvent(EventType::ManualReset, false));
    auto ready_h = *rt->handles().insert(ready_ev, kAccessAll);

    GuestThreadDesc desc;
    desc.module = *mod;
    desc.entry_point = *spin_fn;
    desc.arg0 = ready_h.value();
    auto thr = rt->threads().create_thread(desc);
    if (!thr.has_value()) return 14;

    (void)WaitService::wait_single(*ready_ev, 1ULL, Duration{2'000'000'000ULL});

    // Shutdown with short timeout -> must NOT call TerminateThread, must return InvalidState & strand safely
    auto shut = rt->shutdown(Duration{30'000'000ULL});
    if (shut.has_value() || shut.error().category != ErrorCategory::InvalidState) {
        return 15;
    }
    if (rt->threads().stranded_thread_count() != 1U) {
        return 16;
    }

    bridge().runtime = nullptr;
    std::error_code ec;
    std::filesystem::remove_all(temp_root, ec);
    // Exit process directly so OS reclaims the intentionally stranded infinite-loop thread
    ExitProcess(0);
}

TEST(KernelRuntimeTest, RepeatedInitShutdownCycles) {
    const auto temp_root = std::filesystem::temp_directory_path() /
                           ("pz_m4_cycles_" + std::to_string(GetCurrentProcessId()));
    std::filesystem::create_directories(temp_root);

    pz::memory::MemoryBudgetTracker budget{pz::memory::MemoryBudgetConfig::series_x_configurable()};
    pz::memory::PhysicalMemoryManager phys{budget};
    pz::memory::GuestVaConfig va_cfg;
    va_cfg.aperture_size = binary_mib(16);
    va_cfg.mode = pz::memory::AddressingMode::DirectIdentity;
    va_cfg.partition_count = 4;
    auto va = *pz::memory::GuestVaManager::create(va_cfg, budget, phys);
    pz::exec::UnwindRegistry unwind;
    pz::exec::ModuleLoader loader{*va, phys, unwind};
    pz::exec::ExecutionEngine engine{loader, *va};

    for (int i = 0; i < 4; ++i) {
        KernelRuntimeConfig cfg;
        cfg.sandbox_root = temp_root;
        auto rt = KernelRuntime::create(cfg, *va, loader, engine);
        ASSERT_TRUE(rt.has_value());
        ASSERT_TRUE((*rt)->shutdown(Duration{1'000'000'000ULL}).has_value());
    }

    std::error_code ec;
    std::filesystem::remove_all(temp_root, ec);
}

TEST(IntegratedWorkloadTest, MultiThreadSyncAsyncIoAndChecksumVerification) {
    const auto temp_root = std::filesystem::temp_directory_path() /
                           ("pz_m4_integ_" + std::to_string(GetCurrentProcessId()));
    std::filesystem::create_directories(temp_root);

    constexpr std::uint32_t kWorkers = 4;
    constexpr std::uint32_t kChunkSize = 4096;
    std::vector<std::uint8_t> file_bytes(kWorkers * kChunkSize);
    for (std::size_t i = 0; i < file_bytes.size(); ++i) {
        file_bytes[i] = static_cast<std::uint8_t>((i * 29 + 3) & 0xFF);
    }
    {
        std::ofstream f(temp_root / "workload.bin", std::ios::binary);
        f.write(reinterpret_cast<const char*>(file_bytes.data()),
                static_cast<std::streamsize>(file_bytes.size()));
    }

    pz::memory::MemoryBudgetTracker budget{pz::memory::MemoryBudgetConfig::series_x_configurable()};
    pz::memory::PhysicalMemoryManager phys{budget};
    pz::memory::GuestVaConfig va_cfg;
    va_cfg.aperture_size = binary_mib(16);
    va_cfg.mode = pz::memory::AddressingMode::DirectIdentity;
    va_cfg.partition_count = 4;
    auto va = *pz::memory::GuestVaManager::create(va_cfg, budget, phys);
    pz::exec::UnwindRegistry unwind;
    pz::exec::ModuleLoader loader{*va, phys, unwind};
    pz::exec::ExecutionEngine engine{loader, *va};

    KernelRuntimeConfig cfg;
    cfg.sandbox_root = temp_root;
    auto rt = *KernelRuntime::create(cfg, *va, loader, engine);
    bridge().runtime = rt.get();

    HostImportRegistry imports;
    ASSERT_TRUE(imports.register_typed("pz_guest_imports.dll", "pz_k_event_set", &pz_k_event_set_impl).has_value());
    ASSERT_TRUE(imports.register_typed("pz_guest_imports.dll", "pz_k_event_wait", &pz_k_event_wait_impl).has_value());
    ASSERT_TRUE(imports.register_typed("pz_guest_imports.dll", "pz_k_mutex_lock", &pz_k_mutex_lock_impl).has_value());
    ASSERT_TRUE(imports.register_typed("pz_guest_imports.dll", "pz_k_mutex_unlock", &pz_k_mutex_unlock_impl).has_value());
    ASSERT_TRUE(imports.register_typed("pz_guest_imports.dll", "pz_k_sem_wait", &pz_k_sem_wait_impl).has_value());
    ASSERT_TRUE(imports.register_typed("pz_guest_imports.dll", "pz_k_sem_release", &pz_k_sem_release_impl).has_value());
    ASSERT_TRUE(imports.register_typed("pz_guest_imports.dll", "pz_k_async_read_and_wait", &pz_k_async_read_and_wait_impl).has_value());
    ASSERT_TRUE(imports.register_typed("pz_guest_imports.dll", "pz_k_get_shared_buffer", &pz_k_get_shared_buffer_impl).has_value());
    ASSERT_TRUE(imports.register_typed("pz_guest_imports.dll", "pz_k_report_checksum", &pz_k_report_checksum_impl).has_value());

    const auto mod_path = std::filesystem::path(PZ_PAYLOAD_DIR) / "payload_m4_integrated.dll";
    std::ifstream mfile(mod_path, std::ios::binary | std::ios::ate);
    ASSERT_TRUE(mfile.is_open());
    std::vector<std::byte> mod_bytes(static_cast<std::size_t>(mfile.tellg()));
    mfile.seekg(0, std::ios::beg);
    mfile.read(reinterpret_cast<char*>(mod_bytes.data()), static_cast<std::streamsize>(mod_bytes.size()));

    auto mod = *loader.load_module(mod_bytes, imports);
    auto entry_fn = *loader.resolve_export(mod, "pz_m4_worker_entry");

    // Allocate guest buffer for 4 workers + worker args
    PhysicalBackingDesc bdesc;
    bdesc.size = binary_kib(64);
    bdesc.max_access = PageAccess::ReadWrite;
    auto backing = *phys.allocate(bdesc);
    auto va_h = *va->reserve(VaReserveParams{binary_kib(64), GuestVirtAddr{0}, 0});
    ASSERT_TRUE(va->map_physical(va_h, ByteSize{0}, binary_kib(64), backing, ByteSize{0}, PageAccess::ReadWrite).has_value());
    const GuestVirtAddr buf_base = va->query_allocation(va_h)->guest_base;

    bridge().shared_va_handle = va_h;
    bridge().shared_guest_base = buf_base;
    bridge().worker_buffers.resize(kWorkers);
    bridge().reported_fnv.assign(kWorkers, 0ULL);
    bridge().reported_crc.assign(kWorkers, 0ULL);
    for (std::uint32_t i = 0; i < kWorkers; ++i) {
        bridge().worker_buffers[i] =
            va->translate(GuestVirtAddr{buf_base.value() + i * kChunkSize}, ByteSize{kChunkSize}, PageAccess::ReadWrite)->as_ptr();
    }

    auto file = *rt->filesystem()->open_file_read_only("workload.bin");
    auto file_h = *rt->handles().insert(file, kAccessRead);
    auto start_ev = KernelObjectRef<KernelEvent>(new KernelEvent(EventType::ManualReset, false));
    auto start_h = *rt->handles().insert(start_ev, kAccessAll);
    auto mtx = KernelObjectRef<KernelMutex>(new KernelMutex(false));
    auto mtx_h = *rt->handles().insert(mtx, kAccessAll);
    auto sem = KernelObjectRef<KernelSemaphore>(new KernelSemaphore(2, 2));
    auto sem_h = *rt->handles().insert(sem, kAccessAll);

    struct GuestArgsLayout {
        std::uint32_t worker_idx;
        std::uint32_t chunk_size;
        std::uint64_t file_handle;
        std::uint64_t file_offset;
        std::uint64_t start_event;
        std::uint64_t done_event;
        std::uint64_t mutex_handle;
        std::uint64_t sem_handle;
    };

    auto* args_mem = reinterpret_cast<GuestArgsLayout*>(
        va->translate(GuestVirtAddr{buf_base.value() + binary_kib(32).value()}, ByteSize{4096}, PageAccess::ReadWrite)->as_ptr());

    std::vector<GuestHandle> done_handles;
    std::vector<GuestHandle> thread_handles;
    for (std::uint32_t i = 0; i < kWorkers; ++i) {
        auto done_ev = KernelObjectRef<KernelEvent>(new KernelEvent(EventType::ManualReset, false));
        auto done_h = *rt->handles().insert(done_ev, kAccessAll);
        done_handles.push_back(done_h);

        args_mem[i] = GuestArgsLayout{
            i, kChunkSize, file_h.value(), static_cast<std::uint64_t>(i) * kChunkSize,
            start_h.value(), done_h.value(), mtx_h.value(), sem_h.value()};

        GuestThreadDesc td;
        td.module = mod;
        td.entry_point = entry_fn;
        td.arg0 = reinterpret_cast<std::uintptr_t>(&args_mem[i]);
        auto thr = *rt->threads().create_thread(td);
        thread_handles.push_back(thr.first);
    }

    // Active guest thread must block unload_module!
    EXPECT_EQ(loader.unload_module(mod).error().category, ErrorCategory::InvalidState);

    start_ev->set();

    for (std::uint32_t i = 0; i < kWorkers; ++i) {
        ASSERT_EQ(rt->threads().join_thread(thread_handles[i], Duration{5'000'000'000ULL})->status, WaitStatus::Signaled);
        auto thr = *rt->handles().resolve_as<pz::kernel::GuestThread>(
            thread_handles[i], KernelObjectType::Thread, kAccessAll);
        EXPECT_EQ(thr->info().exit_code, 0ULL);

        // Verify FNV-1a matches host computation
        std::uint64_t expected_fnv = 14695981039346656037ULL;
        for (std::uint32_t b = 0; b < kChunkSize; ++b) {
            expected_fnv ^= static_cast<std::uint64_t>(file_bytes[i * kChunkSize + b]);
            expected_fnv *= 1099511628211ULL;
        }
        EXPECT_EQ(bridge().reported_fnv[i], expected_fnv);
    }

    ASSERT_TRUE(rt->shutdown(Duration{2'000'000'000ULL}).has_value());
    ASSERT_TRUE(va->release(va_h).has_value());
    ASSERT_TRUE(phys.release(backing).has_value());
    ASSERT_TRUE(loader.unload_module(mod).has_value());
    bridge().runtime = nullptr;

    std::error_code ec;
    std::filesystem::remove_all(temp_root, ec);
}

TEST(KernelRuntimeTest, NonCooperativeThreadStrandedOnShutdownInChildProcess) {
    wchar_t exe_path[MAX_PATH]{};
    ASSERT_GT(GetModuleFileNameW(nullptr, exe_path, MAX_PATH), 0U);

    std::wstring cmd = std::wstring(L"\"") + exe_path + L"\" --pz-child-case=stranded_thread";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    ASSERT_TRUE(CreateProcessW(
        exe_path, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi));

    const DWORD wait_rc = WaitForSingleObject(pi.hProcess, 5000);
    DWORD exit_code = 255;
    if (wait_rc == WAIT_TIMEOUT) {
        TerminateProcess(pi.hProcess, 254);
    } else {
        GetExitCodeProcess(pi.hProcess, &exit_code);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    ASSERT_NE(wait_rc, static_cast<DWORD>(WAIT_TIMEOUT));
    EXPECT_EQ(exit_code, 0U);
}

TEST(RandomizedKernelTest, SeededHandleAndSyncOracle) {
    pz::kernel::GuestHandleTable table;
    std::mt19937_64 rng{0x9E37'79B9'7F4A'7C15ULL};

    struct OracleEntry {
        GuestHandle handle{};
        bool signaled{false};
    };
    std::vector<OracleEntry> live;

    for (int step = 0; step < 400; ++step) {
        const std::uint64_t op = rng() % 4;
        if (op == 0 || live.empty()) {
            auto ev = KernelObjectRef<KernelEvent>(new KernelEvent(EventType::ManualReset, false));
            auto h = table.insert(ev, kAccessAll);
            ASSERT_TRUE(h.has_value());
            live.push_back(OracleEntry{*h, false});
        } else if (op == 1) {
            const std::size_t idx = rng() % live.size();
            auto ev = table.resolve_as<KernelEvent>(
                live[idx].handle, KernelObjectType::Event, kAccessAll);
            ASSERT_TRUE(ev.has_value());
            if ((rng() % 2) == 0) {
                (*ev)->set();
                live[idx].signaled = true;
            } else {
                (*ev)->reset();
                live[idx].signaled = false;
            }
            EXPECT_EQ((*ev)->is_signaled(), live[idx].signaled);
        } else if (op == 2) {
            const std::size_t idx = rng() % live.size();
            auto ev = table.resolve_as<KernelEvent>(
                live[idx].handle, KernelObjectType::Event, kAccessSynchronize);
            ASSERT_TRUE(ev.has_value());
            auto wr = WaitService::wait_single(**ev, 1ULL, Duration{0});
            ASSERT_TRUE(wr.has_value());
            EXPECT_EQ(wr->status == WaitStatus::Signaled, live[idx].signaled);
        } else {
            const std::size_t idx = rng() % live.size();
            const GuestHandle h = live[idx].handle;
            ASSERT_TRUE(table.close(h).has_value());
            EXPECT_FALSE(table.close(h).has_value());
            live.erase(live.begin() + static_cast<std::ptrdiff_t>(idx));
        }
        EXPECT_EQ(table.active_handle_count(), live.size());
    }

    table.close_all();
    EXPECT_EQ(table.active_handle_count(), 0U);
}

}  // namespace

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--pz-child-case=stranded_thread") {
            SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
            return run_noncooperative_child_case();
        }
    }
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
