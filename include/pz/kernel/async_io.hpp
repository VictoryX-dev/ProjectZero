// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <pz/core/error.hpp>
#include <pz/core/time.hpp>
#include <pz/core/types.hpp>
#include <pz/exec/module_loader.hpp>
#include <pz/kernel/filesystem.hpp>
#include <pz/kernel/handle_table.hpp>
#include <pz/kernel/sync_primitives.hpp>
#include <pz/memory/guest_va_manager.hpp>
#include <pz/memory/os_memory_interface.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>

namespace pz::kernel {

struct IoRequestTag {};
using IoRequestId = core::StrongId<IoRequestTag, std::uint64_t>;

enum class IoPriority : std::uint8_t {
    Low = 0,
    Normal = 1,
    High = 2,
};

enum class IoRequestState : std::uint8_t {
    Free = 0,
    Submitted = 1,
    PendingOs = 2,
    CancelRequested = 3,
    TerminalCompleted = 4,
    Reclaimed = 5,
};

struct IoCompletionResult {
    IoRequestId request_id{};
    core::Status status{};
    std::uint64_t bytes_transferred{0};
    bool was_cancelled{false};
    bool hit_eof{false};
};

struct AsyncReadRequest {
    GuestHandle file_handle{};
    memory::VaHandle dest_va_handle{};
    core::GuestVirtAddr dest_guest_addr{0};
    core::ByteSize byte_count{0};
    std::uint64_t file_offset{0};
    IoPriority priority{IoPriority::Normal};
    GuestHandle completion_event{};
    exec::ModuleHandle callback_module{};
    bool auto_reclaim{false};
    std::move_only_function<void(const IoCompletionResult&)> completion_callback{};
};

struct AsyncIoConfig {
    std::uint32_t max_in_flight_requests{1024};
    std::uint32_t iocp_worker_threads{2};
};

struct AsyncIoMetrics {
    std::uint64_t total_submitted{0};
    std::uint64_t total_completed{0};
    std::uint64_t total_cancelled{0};
    std::uint64_t current_in_flight{0};
    std::uint64_t peak_in_flight{0};
    std::uint64_t os_read_file_calls{0};
    std::uint64_t os_gqcs_calls{0};
    std::uint64_t os_cancel_calls{0};
    memory::LockContentionSnapshot contention{};
};

class IAsyncIoBackend {
public:
    virtual ~IAsyncIoBackend() = default;

    [[nodiscard]] virtual core::Status associate_file(const SandboxedFile& file) noexcept = 0;
    [[nodiscard]] virtual std::string_view backend_name() const noexcept = 0;
};

class AsyncIoEngine {
public:
    [[nodiscard]] static core::Result<std::unique_ptr<AsyncIoEngine>> create(
        const AsyncIoConfig& config,
        GuestHandleTable& handles,
        memory::GuestVaManager& va_mgr,
        exec::ModuleLoader* module_loader = nullptr) noexcept;

    ~AsyncIoEngine() noexcept;

    AsyncIoEngine(const AsyncIoEngine&) = delete;
    AsyncIoEngine& operator=(const AsyncIoEngine&) = delete;

    [[nodiscard]] core::Result<IoRequestId> submit_read(AsyncReadRequest request) noexcept;
    [[nodiscard]] core::Status submit_read_batch(
        std::span<AsyncReadRequest> requests,
        std::span<core::Result<IoRequestId>> out_ids) noexcept;

    [[nodiscard]] core::Status cancel_request(IoRequestId request_id) noexcept;
    [[nodiscard]] core::Result<IoCompletionResult> query_completion(IoRequestId request_id) const noexcept;
    [[nodiscard]] core::Result<IoRequestState> query_state(IoRequestId request_id) const noexcept;
    [[nodiscard]] core::Status acknowledge_and_reclaim(IoRequestId request_id) noexcept;

    [[nodiscard]] core::Status drain_all(core::Duration timeout) noexcept;
    [[nodiscard]] core::Status shutdown(core::Duration timeout) noexcept;
    [[nodiscard]] AsyncIoMetrics metrics() const noexcept;
    [[nodiscard]] const IAsyncIoBackend& backend() const noexcept;

private:
    struct Impl;
    struct ImplDeleter {
        void operator()(Impl* p) const noexcept;
    };
    explicit AsyncIoEngine(std::unique_ptr<Impl, ImplDeleter> impl) noexcept;
    std::unique_ptr<Impl, ImplDeleter> impl_{};
};

}  // namespace pz::kernel
