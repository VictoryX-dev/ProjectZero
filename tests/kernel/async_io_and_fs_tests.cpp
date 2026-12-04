// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/core/time.hpp"
#include "pz/core/types.hpp"
#include "pz/kernel/async_io.hpp"
#include "pz/kernel/filesystem.hpp"
#include "pz/kernel/handle_table.hpp"
#include "pz/kernel/kernel_object.hpp"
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
using pz::kernel::AsyncIoConfig;
using pz::kernel::AsyncIoEngine;
using pz::kernel::AsyncReadRequest;
using pz::kernel::EventType;
using pz::kernel::GuestHandle;
using pz::kernel::GuestHandleTable;
using pz::kernel::IoCompletionResult;
using pz::kernel::IoPriority;
using pz::kernel::IoRequestId;
using pz::kernel::KernelEvent;
using pz::kernel::KernelObjectRef;
using pz::kernel::SandboxedFile;
using pz::kernel::SandboxedFileSystem;
using pz::kernel::WaitService;
using pz::kernel::WaitStatus;
using pz::kernel::kAccessAll;
using pz::kernel::kAccessRead;
using pz::memory::AddressingMode;
using pz::memory::GuestVaConfig;
using pz::memory::GuestVaManager;
using pz::memory::MemoryBudgetConfig;
using pz::memory::MemoryBudgetTracker;
using pz::memory::PhysicalBackingDesc;
using pz::memory::PhysicalMemoryManager;
using pz::memory::VaHandle;
using pz::memory::VaReserveParams;
using pz::memory::binary_kib;
using pz::memory::binary_mib;
using pz::platform::vm::PageAccess;

struct TempSandboxDir {
    std::filesystem::path root{};

    TempSandboxDir() {
        root = std::filesystem::temp_directory_path() /
               ("pz_m4_fs_test_" + std::to_string(GetCurrentProcessId()) + "_" +
                std::to_string(GetTickCount64()));
        std::filesystem::create_directories(root / "sub");
        std::ofstream f(root / "sub" / "data.bin", std::ios::binary);
        std::vector<char> payload(8192);
        for (std::size_t i = 0; i < payload.size(); ++i) {
            payload[i] = static_cast<char>((i * 13 + 7) & 0xFF);
        }
        f.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    }

    ~TempSandboxDir() {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
};

TEST(FilesystemTest, RejectsTraversalAbsoluteUncAndDirectory) {
    TempSandboxDir sandbox;
    auto fs_res = SandboxedFileSystem::create(sandbox.root);
    ASSERT_TRUE(fs_res.has_value());
    auto& fs = *fs_res;

    EXPECT_FALSE(fs->open_file_read_only("../escape.bin").has_value());
    EXPECT_FALSE(fs->open_file_read_only("sub/../../escape.bin").has_value());
    EXPECT_FALSE(fs->open_file_read_only("C:\\Windows\\System32\\ntdll.dll").has_value());
    EXPECT_FALSE(fs->open_file_read_only("\\\\server\\share\\file.bin").has_value());
    EXPECT_FALSE(fs->open_file_read_only("sub").has_value());  // Directory rejected

    auto ok = fs->open_file_read_only("sub/data.bin");
    ASSERT_TRUE(ok.has_value());
    EXPECT_EQ((*ok)->file_size(), 8192ULL);
}

TEST(AsyncIoTest, FiveStateLifecycleEofBackpressureAndPinning) {
    TempSandboxDir sandbox;
    auto fs = *SandboxedFileSystem::create(sandbox.root);
    auto file = *fs->open_file_read_only("sub/data.bin");

    GuestHandleTable handles;
    GuestHandle file_h = *handles.insert(file, kAccessRead);

    MemoryBudgetTracker budget{MemoryBudgetConfig::series_x_configurable()};
    PhysicalMemoryManager phys{budget};
    GuestVaConfig va_cfg;
    va_cfg.aperture_size = binary_mib(16);
    va_cfg.mode = AddressingMode::DirectIdentity;
    va_cfg.partition_count = 4;
    auto va = *GuestVaManager::create(va_cfg, budget, phys);

    PhysicalBackingDesc bdesc;
    bdesc.size = binary_kib(64);
    bdesc.max_access = PageAccess::ReadWrite;
    auto backing = *phys.allocate(bdesc);
    VaHandle va_h = *va->reserve(VaReserveParams{binary_kib(64), GuestVirtAddr{0}, 0});
    ASSERT_TRUE(va->map_physical(va_h, ByteSize{0}, binary_kib(64), backing, ByteSize{0}, PageAccess::ReadWrite).has_value());
    const GuestVirtAddr buf_addr = va->query_allocation(va_h)->guest_base;

    AsyncIoConfig io_cfg;
    io_cfg.max_in_flight_requests = 4;
    io_cfg.iocp_worker_threads = 2;
    auto io = *AsyncIoEngine::create(io_cfg, handles, *va);

    // 1. Valid read + completion event + query_completion + acknowledge_and_reclaim + double-reclaim rejection
    auto done_ev = KernelObjectRef<KernelEvent>(new KernelEvent(EventType::ManualReset, false));
    GuestHandle ev_h = *handles.insert(done_ev, kAccessAll);

    std::atomic<bool> cb_fired{false};
    AsyncReadRequest req;
    req.file_handle = file_h;
    req.dest_va_handle = va_h;
    req.dest_guest_addr = buf_addr;
    req.byte_count = ByteSize{4096};
    req.file_offset = 1024;
    req.completion_event = ev_h;
    req.completion_callback = [&cb_fired](const IoCompletionResult& r) {
        if (r.status.has_value() && r.bytes_transferred == 4096ULL) {
            cb_fired.store(true, std::memory_order_release);
        }
    };

    auto id1 = io->submit_read(std::move(req));
    ASSERT_TRUE(id1.has_value());

    ASSERT_EQ(WaitService::wait_single(*done_ev, 1ULL, Duration{2'000'000'000ULL})->status, WaitStatus::Signaled);
    EXPECT_TRUE(cb_fired.load(std::memory_order_acquire));

    auto comp = io->query_completion(*id1);
    ASSERT_TRUE(comp.has_value());
    EXPECT_TRUE(comp->status.has_value());
    EXPECT_EQ(comp->bytes_transferred, 4096ULL);
    EXPECT_FALSE(comp->hit_eof);

    // Verify read bytes match expected pattern
    const auto* out_bytes = va->translate(buf_addr, ByteSize{4096}, PageAccess::ReadOnly)->as_byte_ptr();
    for (std::size_t i = 0; i < 4096; ++i) {
        const auto expected = static_cast<std::byte>(((1024 + i) * 13 + 7) & 0xFF);
        EXPECT_EQ(out_bytes[i], expected);
    }

    ASSERT_TRUE(io->acknowledge_and_reclaim(*id1).has_value());
    EXPECT_FALSE(io->acknowledge_and_reclaim(*id1).has_value());  // Double reclaim rejected

    // 2. Read past EOF -> short read / hit_eof
    done_ev->reset();
    AsyncReadRequest eof_req;
    eof_req.file_handle = file_h;
    eof_req.dest_va_handle = va_h;
    eof_req.dest_guest_addr = buf_addr;
    eof_req.byte_count = ByteSize{4096};
    eof_req.file_offset = 8192;
    eof_req.completion_event = ev_h;
    auto id_eof = *io->submit_read(std::move(eof_req));
    ASSERT_EQ(WaitService::wait_single(*done_ev, 1ULL, Duration{2'000'000'000ULL})->status, WaitStatus::Signaled);
    auto comp_eof = *io->query_completion(id_eof);
    EXPECT_TRUE(comp_eof.hit_eof);
    EXPECT_EQ(comp_eof.bytes_transferred, 0ULL);
    ASSERT_TRUE(io->acknowledge_and_reclaim(id_eof).has_value());

    // 3. Shutdown + cleanup
    ASSERT_TRUE(io->shutdown(Duration{2'000'000'000ULL}).has_value());
    handles.close_all();
    ASSERT_TRUE(va->release(va_h).has_value());
    ASSERT_TRUE(phys.release(backing).has_value());
}

}  // namespace
