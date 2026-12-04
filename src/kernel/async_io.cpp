// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>

#include <pz/core/checked_math.hpp>
#include <pz/kernel/async_io.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <numeric>
#include <thread>
#include <unordered_map>
#include <vector>

namespace pz::kernel {

namespace {

constexpr ULONG_PTR kIocpShutdownKey = static_cast<ULONG_PTR>(~std::uintptr_t{0});
constexpr ULONG_PTR kIocpFileKey     = static_cast<ULONG_PTR>(0x505A494F);  // "PZIO"

struct IoOverlappedEnvelope {
    OVERLAPPED overlapped{};  // Must be first member for O(1) recovery from LPOVERLAPPED
    std::uint32_t slot_index{0};
    std::uint64_t request_id{0};
};

class Win32IocpBackend final : public IAsyncIoBackend {
public:
    explicit Win32IocpBackend(HANDLE iocp) noexcept : iocp_(iocp) {}

    ~Win32IocpBackend() override {
        close();
    }

    [[nodiscard]] HANDLE iocp_handle() const noexcept { return iocp_; }

    void close() noexcept {
        if (iocp_ != nullptr) {
            CloseHandle(iocp_);
            iocp_ = nullptr;
        }
    }

    [[nodiscard]] core::Status associate_file(const SandboxedFile& file) noexcept override {
        if (iocp_ == nullptr) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "IOCP backend is closed"));
        }

        void* existing = file.associated_iocp();
        if (existing == iocp_) {
            return {};
        }
        if (existing != nullptr && existing != iocp_) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "SandboxedFile is already associated with a different IOCP instance"));
        }

        std::lock_guard lock(assoc_mutex_);
        existing = file.associated_iocp();
        if (existing == iocp_) {
            return {};
        }
        if (existing != nullptr) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "SandboxedFile is already associated with a different IOCP instance"));
        }

        HANDLE res = CreateIoCompletionPort(
            static_cast<HANDLE>(file.native_handle()),
            iocp_,
            kIocpFileKey,
            0);
        if (res == nullptr) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "CreateIoCompletionPort failed to associate SandboxedFile",
                static_cast<std::uint32_t>(GetLastError())));
        }

        void* expected_null = nullptr;
        (void)file.try_mark_associated_iocp(expected_null, iocp_);
        return {};
    }

    [[nodiscard]] std::string_view backend_name() const noexcept override {
        return "Win32IocpOverlapped";
    }

private:
    HANDLE iocp_{nullptr};
    std::mutex assoc_mutex_{};
};

struct IoRequestSlot {
    IoOverlappedEnvelope env{};
    IoRequestState state{IoRequestState::Free};
    std::uint64_t request_id{0};
    bool submit_call_active{false};
    std::uint32_t cancel_refs{0};  // Prevents slot reuse ABA while CancelIoEx is in flight
    bool deferred_auto_reclaim{false};
    bool delivery_complete{false};
    bool auto_reclaim{false};
    IoPriority priority{IoPriority::Normal};
    std::uint64_t file_offset{0};
    std::uint64_t byte_count{0};
    KernelObjectRef<SandboxedFile> file{};
    memory::VaPinGuard va_pin{};
    exec::ModuleExecutionLease module_lease{};
    KernelObjectRef<KernelEvent> completion_event{};
    std::move_only_function<void(const IoCompletionResult&)> completion_callback{};
    IoCompletionResult completion_result{};
};

}  // namespace

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

struct AsyncIoEngine::Impl {
    Impl(
        const AsyncIoConfig& cfg,
        GuestHandleTable& h,
        memory::GuestVaManager& vm,
        exec::ModuleLoader* ml,
        std::unique_ptr<Win32IocpBackend> b)
        : config(cfg),
          handles(h),
          va_mgr(vm),
          module_loader(ml),
          backend(std::move(b)),
          slots(std::make_unique<IoRequestSlot[]>(cfg.max_in_flight_requests)) {
        free_slots.reserve(cfg.max_in_flight_requests);
        for (std::uint32_t i = cfg.max_in_flight_requests; i > 0; --i) {
            const std::uint32_t idx = i - 1u;
            slots[idx].env.slot_index = idx;
            free_slots.push_back(idx);
        }
    }

    AsyncIoConfig config{};
    GuestHandleTable& handles;
    memory::GuestVaManager& va_mgr;
    exec::ModuleLoader* module_loader{nullptr};
    std::unique_ptr<Win32IocpBackend> backend{};

    std::unique_ptr<IoRequestSlot[]> slots{};
    mutable memory::ContentionMutex pool_mutex_{};  // Level 0.8 (ADR-018)
    std::vector<std::uint32_t> free_slots{};
    std::unordered_map<std::uint64_t, std::uint32_t> active_id_to_slot{};
    std::uint64_t next_request_id{1};

    std::atomic<bool> shutting_down{false};
    bool workers_stopped{false};

    std::mutex drain_mutex_{};
    std::condition_variable drain_cv_{};

    std::atomic<std::uint64_t> total_submitted{0};
    std::atomic<std::uint64_t> total_completed{0};
    std::atomic<std::uint64_t> total_cancelled{0};
    std::atomic<std::uint64_t> current_in_flight{0};
    std::atomic<std::uint64_t> peak_in_flight{0};
    std::atomic<std::uint64_t> os_read_file_calls{0};
    std::atomic<std::uint64_t> os_gqcs_calls{0};
    std::atomic<std::uint64_t> os_cancel_calls{0};

    std::vector<std::thread> workers{};

    void update_peak_in_flight(std::uint64_t cur) noexcept {
        std::uint64_t prev = peak_in_flight.load(std::memory_order_relaxed);
        while (cur > prev &&
               !peak_in_flight.compare_exchange_weak(
                   prev, cur, std::memory_order_relaxed, std::memory_order_relaxed)) {}
    }

    void notify_if_drained() noexcept {
        if (current_in_flight.load(std::memory_order_acquire) == 0) {
            std::lock_guard lk(drain_mutex_);
            drain_cv_.notify_all();
        }
    }

    void recycle_slot_unlocked(std::uint32_t idx) noexcept {
        auto& slot = slots[idx];
        active_id_to_slot.erase(slot.request_id);
        slot.state = IoRequestState::Free;
        slot.request_id = 0;
        slot.submit_call_active = false;
        slot.cancel_refs = 0;
        slot.deferred_auto_reclaim = false;
        slot.delivery_complete = false;
        slot.auto_reclaim = false;
        slot.completion_result = IoCompletionResult{};
        free_slots.push_back(idx);
    }

    void release_cancel_ref(std::uint32_t idx, std::uint64_t req_id) noexcept {
        std::lock_guard lock(pool_mutex_);
        auto& slot = slots[idx];
        if (slot.request_id == req_id && slot.cancel_refs > 0) {
            --slot.cancel_refs;
            if (slot.cancel_refs == 0 &&
                !slot.submit_call_active &&
                slot.state == IoRequestState::TerminalCompleted &&
                slot.deferred_auto_reclaim) {
                slot.state = IoRequestState::Reclaimed;
                recycle_slot_unlocked(idx);
            }
        }
    }

    void complete_slot_terminal(
        std::uint32_t idx,
        std::uint64_t req_id,
        std::uint64_t bytes_transferred,
        std::uint32_t os_error,
        bool from_iocp) noexcept {
        KernelObjectRef<SandboxedFile> file_to_drop{};
        memory::VaPinGuard pin_to_drop{};
        exec::ModuleExecutionLease lease_to_hold{};
        KernelObjectRef<KernelEvent> event_to_signal{};
        std::move_only_function<void(const IoCompletionResult&)> cb_to_invoke{};
        IoCompletionResult result{};
        bool do_auto_reclaim = false;

        {
            std::lock_guard lock(pool_mutex_);
            auto& slot = slots[idx];
            if (slot.request_id != req_id) {
                return;
            }
            if (slot.state != IoRequestState::PendingOs &&
                slot.state != IoRequestState::CancelRequested &&
                slot.state != IoRequestState::Submitted) {
                return;
            }

            result.request_id = IoRequestId{req_id};
            result.bytes_transferred = bytes_transferred;

            if (os_error == ERROR_OPERATION_ABORTED) {
                result.was_cancelled = true;
                result.status = std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidState,
                    "asynchronous I/O request was cancelled",
                    os_error));
                total_cancelled.fetch_add(1, std::memory_order_relaxed);
            } else if (os_error == ERROR_HANDLE_EOF) {
                result.hit_eof = true;
                result.status = {};
            } else if (os_error != 0) {
                result.status = std::unexpected(core::Error::make(
                    core::ErrorCategory::PlatformWin32,
                    "asynchronous ReadFile completed with OS error",
                    os_error));
            } else {
                result.status = {};
                if (bytes_transferred < slot.byte_count ||
                    (slot.file && slot.file_offset + bytes_transferred >= slot.file->file_size())) {
                    result.hit_eof = (bytes_transferred < slot.byte_count);
                }
            }

            slot.completion_result = result;
            slot.state = IoRequestState::TerminalCompleted;
            do_auto_reclaim = slot.auto_reclaim;

            file_to_drop = std::move(slot.file);
            pin_to_drop = std::move(slot.va_pin);
            lease_to_hold = std::move(slot.module_lease);
            event_to_signal = std::move(slot.completion_event);
            cb_to_invoke = std::move(slot.completion_callback);

            if (!from_iocp) {
                slot.submit_call_active = false;
            }

            total_completed.fetch_add(1, std::memory_order_relaxed);
        }

        // Release VaPinGuard and SandboxedFile strictly outside pool_mutex_!
        pin_to_drop = memory::VaPinGuard{};
        file_to_drop.reset();

        // Invoke completion callback strictly outside all internal locks while holding ModuleExecutionLease.
        if (cb_to_invoke) {
            cb_to_invoke(result);
        }

        // Release ModuleExecutionLease AFTER callback returns!
        lease_to_hold = exec::ModuleExecutionLease{};

        // Publish delivery_complete BEFORE signaling completion_event or waking drain_all()
        // so any woken waiter calling query_completion() / acknowledge_and_reclaim() is guaranteed
        // to observe delivery_complete == true!
        {
            std::lock_guard lock(pool_mutex_);
            auto& slot = slots[idx];
            if (slot.request_id == req_id && slot.state == IoRequestState::TerminalCompleted) {
                slot.delivery_complete = true;
                if (do_auto_reclaim) {
                    if (slot.submit_call_active || slot.cancel_refs > 0) {
                        slot.deferred_auto_reclaim = true;
                    } else {
                        slot.state = IoRequestState::Reclaimed;
                        recycle_slot_unlocked(idx);
                    }
                }
            }
        }

        // Signal optional completion event strictly outside pool_mutex_.
        if (event_to_signal) {
            event_to_signal->set();
            event_to_signal.reset();
        }

        current_in_flight.fetch_sub(1, std::memory_order_acq_rel);
        notify_if_drained();
    }

    void worker_loop() noexcept {
        constexpr ULONG kMaxBatch = 32;
        OVERLAPPED_ENTRY entries[kMaxBatch]{};

        for (;;) {
            ULONG count = 0;
            const BOOL ok = GetQueuedCompletionStatusEx(
                backend->iocp_handle(),
                entries,
                kMaxBatch,
                &count,
                INFINITE,
                FALSE);
            os_gqcs_calls.fetch_add(1, std::memory_order_relaxed);

            if (ok == 0) {
                if (shutting_down.load(std::memory_order_acquire)) {
                    return;
                }
                continue;
            }

            std::uint32_t shutdown_packets_seen = 0;
            for (ULONG i = 0; i < count; ++i) {
                const auto& e = entries[i];
                if (e.lpCompletionKey == kIocpShutdownKey || e.lpOverlapped == nullptr) {
                    ++shutdown_packets_seen;
                    continue;
                }

                auto* env = reinterpret_cast<IoOverlappedEnvelope*>(e.lpOverlapped);
                const std::uint32_t idx = env->slot_index;
                const std::uint64_t req_id = env->request_id;

                std::uint32_t os_err = 0;
                std::uint64_t bytes = static_cast<std::uint64_t>(e.dwNumberOfBytesTransferred);
                {
                    KernelObjectRef<SandboxedFile> file_ref{};
                    {
                        std::lock_guard lock(pool_mutex_);
                        if (idx < config.max_in_flight_requests && slots[idx].request_id == req_id) {
                            file_ref = slots[idx].file;
                        }
                    }
                    if (file_ref) {
                        DWORD transferred = 0;
                        if (GetOverlappedResult(
                                static_cast<HANDLE>(file_ref->native_handle()),
                                &env->overlapped,
                                &transferred,
                                FALSE) == 0) {
                            os_err = static_cast<std::uint32_t>(GetLastError());
                        } else {
                            bytes = static_cast<std::uint64_t>(transferred);
                        }
                    }
                }

                complete_slot_terminal(idx, req_id, bytes, os_err, true);
            }

            if (shutdown_packets_seen > 0) {
                // Re-post any excess shutdown packets dequeued in this batch so remaining workers wake!
                const HANDLE h = backend->iocp_handle();
                if (h != nullptr) {
                    for (std::uint32_t r = 1; r < shutdown_packets_seen; ++r) {
                        (void)PostQueuedCompletionStatus(h, 0, kIocpShutdownKey, nullptr);
                    }
                }
                return;
            }
        }
    }
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

void AsyncIoEngine::ImplDeleter::operator()(Impl* p) const noexcept {
    delete p;
}

AsyncIoEngine::AsyncIoEngine(std::unique_ptr<Impl, ImplDeleter> impl) noexcept
    : impl_(std::move(impl)) {}

AsyncIoEngine::~AsyncIoEngine() noexcept {
    if (impl_) {
        (void)shutdown(core::Duration{5'000'000'000ULL});
    }
}

core::Result<std::unique_ptr<AsyncIoEngine>> AsyncIoEngine::create(
    const AsyncIoConfig& config,
    GuestHandleTable& handles,
    memory::GuestVaManager& va_mgr,
    exec::ModuleLoader* module_loader) noexcept {
    if (config.max_in_flight_requests == 0 || config.iocp_worker_threads == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "AsyncIoConfig requires non-zero max_in_flight_requests and iocp_worker_threads"));
    }

    HANDLE raw_iocp = CreateIoCompletionPort(
        INVALID_HANDLE_VALUE,
        nullptr,
        0,
        static_cast<DWORD>(config.iocp_worker_threads));
    if (raw_iocp == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "CreateIoCompletionPort failed",
            static_cast<std::uint32_t>(GetLastError())));
    }

    std::unique_ptr<Impl, ImplDeleter> impl;
    try {
        auto backend = std::make_unique<Win32IocpBackend>(raw_iocp);
        raw_iocp = nullptr;  // Ownership transferred to Win32IocpBackend (prevents double CloseHandle)

        impl.reset(new Impl(config, handles, va_mgr, module_loader, std::move(backend)));
        impl->workers.reserve(config.iocp_worker_threads);
        for (std::uint32_t i = 0; i < config.iocp_worker_threads; ++i) {
            impl->workers.emplace_back([raw = impl.get()]() noexcept { raw->worker_loop(); });
        }
        return std::unique_ptr<AsyncIoEngine>(new AsyncIoEngine(std::move(impl)));
    } catch (...) {
        if (impl) {
            impl->shutting_down.store(true, std::memory_order_release);
            const HANDLE h = impl->backend ? impl->backend->iocp_handle() : nullptr;
            if (h != nullptr) {
                for (std::size_t i = 0; i < impl->workers.size(); ++i) {
                    (void)PostQueuedCompletionStatus(h, 0, kIocpShutdownKey, nullptr);
                }
            }
            for (auto& w : impl->workers) {
                if (w.joinable()) {
                    w.join();
                }
            }
            impl->workers.clear();
            if (impl->backend) {
                impl->backend->close();
            }
            impl.reset();
        }
        if (raw_iocp != nullptr) {
            CloseHandle(raw_iocp);
        }
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "failed to initialize AsyncIoEngine"));
    }
}

core::Result<IoRequestId> AsyncIoEngine::submit_read(AsyncReadRequest request) noexcept {
    if (!impl_ || impl_->shutting_down.load(std::memory_order_acquire)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "AsyncIoEngine is shutting down"));
    }

    if (!request.file_handle.is_valid() || !request.dest_va_handle.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "AsyncReadRequest requires valid file_handle and dest_va_handle"));
    }
    if (request.byte_count.is_zero() ||
        request.byte_count.value() > static_cast<std::uint64_t>((std::numeric_limits<DWORD>::max)())) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "AsyncReadRequest byte_count must be in [1, UINT32_MAX]"));
    }
    if (auto end_off = core::checked_add<std::uint64_t>(request.file_offset, request.byte_count.value());
        !end_off.has_value()) {
        return std::unexpected(end_off.error());
    }

    // Level 0.9: resolve handles into intrusive refs before acquiring memory/slot locks.
    auto file_res = impl_->handles.resolve_as<SandboxedFile>(
        request.file_handle, KernelObjectType::File, kAccessRead);
    if (!file_res.has_value()) {
        return std::unexpected(file_res.error());
    }
    KernelObjectRef<SandboxedFile> file_ref = std::move(*file_res);

    KernelObjectRef<KernelEvent> event_ref{};
    if (request.completion_event.is_valid()) {
        auto ev_res = impl_->handles.resolve_as<KernelEvent>(
            request.completion_event, KernelObjectType::Event, kAccessModifyState);
        if (!ev_res.has_value()) {
            return std::unexpected(ev_res.error());
        }
        event_ref = std::move(*ev_res);
    }

    // Level 1.5 -> Level 2: optional callback module lease.
    exec::ModuleExecutionLease mod_lease{};
    if (request.callback_module.is_valid()) {
        if (impl_->module_loader == nullptr) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "callback_module specified but AsyncIoEngine has no ModuleLoader"));
        }
        auto lease_res = impl_->module_loader->acquire_execution_lease(request.callback_module);
        if (!lease_res.has_value()) {
            return std::unexpected(lease_res.error());
        }
        mod_lease = std::move(*lease_res);
    }

    // Level 2: pin destination VA allocation and validate range containment + RW translation.
    auto pin_res = impl_->va_mgr.pin_allocation(request.dest_va_handle);
    if (!pin_res.has_value()) {
        return std::unexpected(pin_res.error());
    }
    memory::VaPinGuard va_pin = std::move(*pin_res);

    auto alloc_info = impl_->va_mgr.query_allocation(request.dest_va_handle);
    if (!alloc_info.has_value()) {
        return std::unexpected(alloc_info.error());
    }
    if (request.dest_guest_addr.value() < alloc_info->guest_base.value()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds,
            "dest_guest_addr lies before pinned dest_va_handle"));
    }
    const std::uint64_t rel_off = request.dest_guest_addr.value() - alloc_info->guest_base.value();
    if (auto sub_st = core::validate_subrange(alloc_info->size.value(), rel_off, request.byte_count.value());
        !sub_st.has_value()) {
        return std::unexpected(sub_st.error());
    }

    auto host_res = impl_->va_mgr.translate(
        request.dest_guest_addr, request.byte_count, platform::vm::PageAccess::ReadWrite);
    if (!host_res.has_value()) {
        return std::unexpected(host_res.error());
    }
    const core::HostVirtAddr dest_host = *host_res;

    if (file_ref->is_unbuffered()) {
        const std::uint64_t align = file_ref->sector_alignment();
        if (!core::is_aligned(request.file_offset, align) ||
            !core::is_aligned(request.byte_count.value(), align) ||
            !core::is_aligned(dest_host.value(), align)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::AlignmentViolation,
                "FILE_FLAG_NO_BUFFERING requires sector-aligned offset, size, and buffer address"));
        }
    }

    if (auto assoc_st = impl_->backend->associate_file(*file_ref); !assoc_st.has_value()) {
        return std::unexpected(assoc_st.error());
    }

    // Level 0.8: reserve pre-allocated slot from pool.
    std::uint32_t slot_idx = 0;
    std::uint64_t req_id = 0;
    KernelObjectRef<SandboxedFile> submit_file_keepalive = file_ref;
    OVERLAPPED* ov_ptr = nullptr;

    {
        std::lock_guard lock(impl_->pool_mutex_);
        if (impl_->shutting_down.load(std::memory_order_acquire)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "AsyncIoEngine is shutting down"));
        }
        if (impl_->free_slots.empty()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory,
                "AsyncIoEngine in-flight slot pool exhausted (backpressure)"));
        }

        slot_idx = impl_->free_slots.back();
        req_id = impl_->next_request_id;

        // Perform map insertion BEFORE moving any RAII handles into slot so OOM leaves
        // file_ref/va_pin/mod_lease/event_ref to destruct strictly outside pool_mutex_!
        try {
            impl_->active_id_to_slot.emplace(req_id, slot_idx);
        } catch (...) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory,
                "failed to index IoRequestId"));
        }

        impl_->free_slots.pop_back();
        ++impl_->next_request_id;

        auto& slot = impl_->slots[slot_idx];
        slot.state = IoRequestState::Submitted;
        slot.request_id = req_id;
        slot.submit_call_active = true;
        slot.cancel_refs = 0;
        slot.deferred_auto_reclaim = false;
        slot.delivery_complete = false;
        slot.auto_reclaim = request.auto_reclaim;
        slot.priority = request.priority;
        slot.file_offset = request.file_offset;
        slot.byte_count = request.byte_count.value();
        slot.file = std::move(file_ref);
        slot.va_pin = std::move(va_pin);
        slot.module_lease = std::move(mod_lease);
        slot.completion_event = std::move(event_ref);
        slot.completion_callback = std::move(request.completion_callback);
        slot.completion_result = IoCompletionResult{};

        std::memset(&slot.env.overlapped, 0, sizeof(OVERLAPPED));
        slot.env.overlapped.Offset = static_cast<DWORD>(request.file_offset & 0xFFFF'FFFFULL);
        slot.env.overlapped.OffsetHigh = static_cast<DWORD>(request.file_offset >> 32u);
        slot.env.slot_index = slot_idx;
        slot.env.request_id = req_id;
        ov_ptr = &slot.env.overlapped;

        slot.state = IoRequestState::PendingOs;

        const std::uint64_t inflight = impl_->current_in_flight.fetch_add(1, std::memory_order_acq_rel) + 1ULL;
        impl_->update_peak_in_flight(inflight);
        impl_->total_submitted.fetch_add(1, std::memory_order_relaxed);
    }

    // Issue overlapped ReadFile strictly outside pool_mutex_.
    HANDLE hfile = static_cast<HANDLE>(submit_file_keepalive->native_handle());
    const BOOL read_ok = ReadFile(
        hfile,
        dest_host.as_ptr(),
        static_cast<DWORD>(request.byte_count.value()),
        nullptr,
        ov_ptr);
    impl_->os_read_file_calls.fetch_add(1, std::memory_order_relaxed);

    const DWORD last_err = (read_ok != 0) ? ERROR_SUCCESS : GetLastError();

    // Win32 IOCP rule: ReadFile == TRUE OR err == ERROR_IO_PENDING => IOCP packet WILL arrive!
    if (read_ok != 0 || last_err == ERROR_IO_PENDING) {
        bool need_deferred_cancel = false;
        {
            std::lock_guard lock(impl_->pool_mutex_);
            auto& slot = impl_->slots[slot_idx];
            if (slot.request_id == req_id) {
                slot.submit_call_active = false;
                if (slot.state == IoRequestState::CancelRequested) {
                    ++slot.cancel_refs;
                    need_deferred_cancel = true;
                } else if (slot.cancel_refs == 0 &&
                           slot.state == IoRequestState::TerminalCompleted &&
                           slot.deferred_auto_reclaim) {
                    slot.state = IoRequestState::Reclaimed;
                    impl_->recycle_slot_unlocked(slot_idx);
                }
            }
        }
        if (need_deferred_cancel) {
            (void)CancelIoEx(hfile, ov_ptr);
            impl_->os_cancel_calls.fetch_add(1, std::memory_order_relaxed);
            impl_->release_cancel_ref(slot_idx, req_id);
        }
        return IoRequestId{req_id};
    }

    // Immediate failure (e.g. ERROR_HANDLE_EOF): NO IOCP packet will arrive -> complete directly.
    impl_->complete_slot_terminal(slot_idx, req_id, 0ULL, static_cast<std::uint32_t>(last_err), false);
    return IoRequestId{req_id};
}

core::Status AsyncIoEngine::submit_read_batch(
    std::span<AsyncReadRequest> requests,
    std::span<core::Result<IoRequestId>> out_ids) noexcept {
    if (requests.size() != out_ids.size()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "submit_read_batch requires requests.size() == out_ids.size()"));
    }
    if (requests.empty()) {
        return {};
    }

    std::vector<std::size_t> order;
    try {
        order.resize(requests.size());
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "failed to allocate priority dispatch index array in submit_read_batch"));
    }

    std::iota(order.begin(), order.end(), std::size_t{0});
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        return static_cast<std::uint8_t>(requests[a].priority) >
               static_cast<std::uint8_t>(requests[b].priority);
    });

    for (std::size_t idx : order) {
        out_ids[idx] = submit_read(std::move(requests[idx]));
    }
    return {};
}

core::Status AsyncIoEngine::cancel_request(IoRequestId request_id) noexcept {
    if (!impl_ || !request_id.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid IoRequestId"));
    }

    KernelObjectRef<SandboxedFile> file_ref{};
    OVERLAPPED* ov_ptr = nullptr;
    std::uint32_t slot_idx = 0;
    bool issue_cancel_now = false;

    {
        std::lock_guard lock(impl_->pool_mutex_);
        auto it = impl_->active_id_to_slot.find(request_id.value());
        if (it == impl_->active_id_to_slot.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "unknown or already reclaimed IoRequestId"));
        }
        slot_idx = it->second;
        auto& slot = impl_->slots[slot_idx];
        if (slot.state == IoRequestState::TerminalCompleted ||
            slot.state == IoRequestState::Reclaimed ||
            slot.state == IoRequestState::Free) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "cannot cancel already-completed IoRequestId"));
        }
        if (slot.state == IoRequestState::CancelRequested) {
            return {};
        }
        slot.state = IoRequestState::CancelRequested;
        if (!slot.submit_call_active && slot.file) {
            ++slot.cancel_refs;
            file_ref = slot.file;
            ov_ptr = &slot.env.overlapped;
            issue_cancel_now = true;
        }
    }

    // Issue CancelIoEx strictly outside pool_mutex_; cancel_refs prevents ABA slot reuse!
    if (issue_cancel_now && file_ref && ov_ptr != nullptr) {
        (void)CancelIoEx(static_cast<HANDLE>(file_ref->native_handle()), ov_ptr);
        impl_->os_cancel_calls.fetch_add(1, std::memory_order_relaxed);
        impl_->release_cancel_ref(slot_idx, request_id.value());
    }
    return {};
}

core::Result<IoCompletionResult> AsyncIoEngine::query_completion(IoRequestId request_id) const noexcept {
    if (!impl_ || !request_id.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid IoRequestId"));
    }

    std::lock_guard lock(impl_->pool_mutex_);
    auto it = impl_->active_id_to_slot.find(request_id.value());
    if (it == impl_->active_id_to_slot.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "IoRequestId not found or already reclaimed"));
    }
    const auto& slot = impl_->slots[it->second];
    if (slot.state != IoRequestState::TerminalCompleted || !slot.delivery_complete) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "IoRequestId has not reached terminal completion yet"));
    }
    return slot.completion_result;
}

core::Result<IoRequestState> AsyncIoEngine::query_state(IoRequestId request_id) const noexcept {
    if (!impl_ || !request_id.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid IoRequestId"));
    }

    std::lock_guard lock(impl_->pool_mutex_);
    auto it = impl_->active_id_to_slot.find(request_id.value());
    if (it == impl_->active_id_to_slot.end()) {
        return IoRequestState::Reclaimed;
    }
    return impl_->slots[it->second].state;
}

core::Status AsyncIoEngine::acknowledge_and_reclaim(IoRequestId request_id) noexcept {
    if (!impl_ || !request_id.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid IoRequestId"));
    }

    std::lock_guard lock(impl_->pool_mutex_);
    auto it = impl_->active_id_to_slot.find(request_id.value());
    if (it == impl_->active_id_to_slot.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "IoRequestId not found or already reclaimed"));
    }

    const std::uint32_t idx = it->second;
    auto& slot = impl_->slots[idx];
    if (slot.state != IoRequestState::TerminalCompleted ||
        !slot.delivery_complete ||
        slot.submit_call_active ||
        slot.cancel_refs > 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "cannot reclaim IoRequestId before terminal completion and callback delivery"));
    }

    slot.state = IoRequestState::Reclaimed;
    impl_->recycle_slot_unlocked(idx);
    return {};
}

core::Status AsyncIoEngine::drain_all(core::Duration timeout) noexcept {
    if (!impl_) {
        return {};
    }

    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::nanoseconds(timeout.nanoseconds);
    std::unique_lock lk(impl_->drain_mutex_);
    const bool done = impl_->drain_cv_.wait_until(lk, deadline, [&]() noexcept {
        return impl_->current_in_flight.load(std::memory_order_acquire) == 0;
    });
    if (!done) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "timed out draining in-flight asynchronous I/O requests"));
    }
    return {};
}

core::Status AsyncIoEngine::shutdown(core::Duration timeout) noexcept {
    if (!impl_) {
        return {};
    }

    impl_->shutting_down.store(true, std::memory_order_release);

    struct CancelItem {
        std::uint32_t idx{0};
        std::uint64_t req_id{0};
        KernelObjectRef<SandboxedFile> file{};
        OVERLAPPED* ov{nullptr};
    };

    std::vector<CancelItem> to_cancel;
    {
        std::lock_guard lock(impl_->pool_mutex_);
        if (impl_->workers_stopped) {
            return {};
        }
        for (const auto& [id, idx] : impl_->active_id_to_slot) {
            auto& slot = impl_->slots[idx];
            if (slot.state == IoRequestState::PendingOs) {
                // ALWAYS transition PendingOs -> CancelRequested so an active submit_read
                // also fires deferred CancelIoEx upon returning from ReadFile!
                slot.state = IoRequestState::CancelRequested;
                if (!slot.submit_call_active && slot.file) {
                    try {
                        to_cancel.push_back(CancelItem{idx, id, slot.file, &slot.env.overlapped});
                        ++slot.cancel_refs;
                    } catch (...) {
                    }
                }
            }
        }
    }

    for (auto& item : to_cancel) {
        (void)CancelIoEx(static_cast<HANDLE>(item.file->native_handle()), item.ov);
        impl_->os_cancel_calls.fetch_add(1, std::memory_order_relaxed);
        impl_->release_cancel_ref(item.idx, item.req_id);
    }
    to_cancel.clear();

    auto drain_st = drain_all(timeout);

    const HANDLE iocp = impl_->backend->iocp_handle();
    if (iocp != nullptr) {
        for (std::size_t i = 0; i < impl_->workers.size(); ++i) {
            (void)PostQueuedCompletionStatus(iocp, 0, kIocpShutdownKey, nullptr);
        }
    }
    for (auto& w : impl_->workers) {
        if (w.joinable()) {
            w.join();
        }
    }
    impl_->workers.clear();

    {
        std::lock_guard lock(impl_->pool_mutex_);
        impl_->workers_stopped = true;
        // Zero-allocation reclamation of any unacknowledged TerminalCompleted slots.
        for (std::uint32_t idx = 0; idx < impl_->config.max_in_flight_requests; ++idx) {
            if (impl_->slots[idx].state == IoRequestState::TerminalCompleted) {
                impl_->slots[idx].state = IoRequestState::Reclaimed;
                impl_->recycle_slot_unlocked(idx);
            }
        }
    }

    impl_->backend->close();
    return drain_st;
}

AsyncIoMetrics AsyncIoEngine::metrics() const noexcept {
    AsyncIoMetrics m{};
    if (!impl_) {
        return m;
    }
    m.total_submitted = impl_->total_submitted.load(std::memory_order_relaxed);
    m.total_completed = impl_->total_completed.load(std::memory_order_relaxed);
    m.total_cancelled = impl_->total_cancelled.load(std::memory_order_relaxed);
    m.current_in_flight = impl_->current_in_flight.load(std::memory_order_acquire);
    m.peak_in_flight = impl_->peak_in_flight.load(std::memory_order_relaxed);
    m.os_read_file_calls = impl_->os_read_file_calls.load(std::memory_order_relaxed);
    m.os_gqcs_calls = impl_->os_gqcs_calls.load(std::memory_order_relaxed);
    m.os_cancel_calls = impl_->os_cancel_calls.load(std::memory_order_relaxed);
    m.contention = impl_->pool_mutex_.snapshot();
    return m;
}

const IAsyncIoBackend& AsyncIoEngine::backend() const noexcept {
    return *impl_->backend;
}

}  // namespace pz::kernel
