// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/graphics/execute_indirect.hpp"

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "pz/core/checked_math.hpp"
#include "pz/graphics/command_submission.hpp"
#include "pz/memory/os_memory_interface.hpp"

namespace pz::graphics {

namespace {

using Microsoft::WRL::ComPtr;

[[nodiscard]] bool is_terminal_action(IndirectArgKind k) noexcept {
    return k == IndirectArgKind::Draw ||
           k == IndirectArgKind::DrawIndexed ||
           k == IndirectArgKind::Dispatch;
}

[[nodiscard]] bool requires_root_signature(IndirectArgKind k) noexcept {
    return k == IndirectArgKind::Constant ||
           k == IndirectArgKind::ConstantBufferView ||
           k == IndirectArgKind::ShaderResourceView ||
           k == IndirectArgKind::UnorderedAccessView;
}

[[nodiscard]] std::uint32_t arg_byte_size(const IndirectArgDesc& arg) noexcept {
    switch (arg.kind) {
        case IndirectArgKind::Draw:
            return sizeof(D3D12_DRAW_ARGUMENTS);  // 16
        case IndirectArgKind::DrawIndexed:
            return sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);  // 20
        case IndirectArgKind::Dispatch:
            return sizeof(D3D12_DISPATCH_ARGUMENTS);  // 12
        case IndirectArgKind::Constant:
            return arg.num_32bit_values * 4u;
        case IndirectArgKind::VertexBufferView:
            return sizeof(D3D12_VERTEX_BUFFER_VIEW);  // 16
        case IndirectArgKind::IndexBufferView:
            return sizeof(D3D12_INDEX_BUFFER_VIEW);  // 16
        case IndirectArgKind::ConstantBufferView:
        case IndirectArgKind::ShaderResourceView:
        case IndirectArgKind::UnorderedAccessView:
            return sizeof(D3D12_GPU_VIRTUAL_ADDRESS);  // 8
    }
    return 0;
}

}  // namespace

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

struct IndirectExecutionManager::Impl {
    struct SignatureRecord {
        IndirectSignatureHandle handle{};
        ComPtr<ID3D12CommandSignature> cmd_sig{};
        IndirectArgKind terminal_kind{IndirectArgKind::Draw};
        std::uint32_t byte_stride{0};
        RootSignatureHandle root_sig_handle{};
        std::uint64_t root_sig_hash{0};
        bool uses_root_sig{false};
    };

    D3d12DeviceContext& device;
    GpuMemoryManager& gpu_memory;
    PipelineCache& pipeline_cache;
    memory::RetirementManager& retirement;

    mutable memory::ContentionSharedMutex mutex{};
    std::unordered_map<std::uint64_t, SignatureRecord> signatures{};
    std::vector<ComPtr<ID3D12CommandSignature>> parked_until_shutdown{};
    std::atomic<std::uint64_t> next_sig_id{1};
    std::atomic<std::uint64_t> next_retire_key{1};

    Impl(
        D3d12DeviceContext& dev,
        GpuMemoryManager& mem,
        PipelineCache& pc,
        memory::RetirementManager& ret) noexcept
        : device(dev), gpu_memory(mem), pipeline_cache(pc), retirement(ret) {}

    ~Impl() noexcept {
        shutdown_internal();
    }

    void shutdown_internal() noexcept {
        (void)retirement.poll();
        std::vector<ComPtr<ID3D12CommandSignature>> to_drop{};
        {
            std::unique_lock lock{mutex};
            for (auto& [k, rec] : signatures) {
                (void)k;
                to_drop.push_back(std::move(rec.cmd_sig));
            }
            signatures.clear();
            for (auto& p : parked_until_shutdown) {
                to_drop.push_back(std::move(p));
            }
            parked_until_shutdown.clear();
        }
        to_drop.clear();
    }
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

void IndirectExecutionManager::ImplDeleter::operator()(Impl* p) const noexcept {
    delete p;
}

IndirectExecutionManager::IndirectExecutionManager(
    std::unique_ptr<Impl, ImplDeleter> impl) noexcept
    : impl_(std::move(impl)) {}

IndirectExecutionManager::~IndirectExecutionManager() noexcept = default;

core::Result<std::unique_ptr<IndirectExecutionManager>> IndirectExecutionManager::create(
    D3d12DeviceContext& device,
    GpuMemoryManager& gpu_memory,
    PipelineCache& pipeline_cache,
    memory::RetirementManager& retirement) noexcept {
    if (device.native_device() == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "IndirectExecutionManager requires initialized D3D12 device"));
    }
    std::unique_ptr<Impl, ImplDeleter> impl(
        new (std::nothrow) Impl(device, gpu_memory, pipeline_cache, retirement));
    if (!impl) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to allocate IndirectExecutionManager::Impl"));
    }
    try {
        return std::unique_ptr<IndirectExecutionManager>(
            new IndirectExecutionManager(std::move(impl)));
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to allocate IndirectExecutionManager"));
    }
}

core::Result<IndirectSignatureHandle> IndirectExecutionManager::create_signature(
    const IndirectSignatureDesc& desc) noexcept {
    if (!impl_ || impl_->device.native_device() == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "IndirectExecutionManager not initialized"));
    }
    if (desc.args.empty()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "IndirectSignatureDesc requires >= 1 argument"));
    }
    if (desc.byte_stride == 0 || (desc.byte_stride % 4u) != 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::AlignmentViolation,
            "ExecuteIndirect byte_stride must be non-zero and 4-byte aligned"));
    }

    // Validate ordering: state-changing args strictly before a single terminal Draw/DrawIndexed/Dispatch.
    if (!is_terminal_action(desc.args.back().kind)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "final ExecuteIndirect argument must be Draw, DrawIndexed, or Dispatch"));
    }

    bool needs_rs = false;
    std::uint64_t packed_stride = 0;
    std::vector<D3D12_INDIRECT_ARGUMENT_DESC> d3d_args{};
    try {
        d3d_args.reserve(desc.args.size());
        for (std::size_t i = 0; i < desc.args.size(); ++i) {
            const IndirectArgDesc& arg = desc.args[i];
            if (i + 1 < desc.args.size() && is_terminal_action(arg.kind)) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument,
                    "ExecuteIndirect terminal Draw/Dispatch argument must appear last and only once"));
            }
            if (arg.kind == IndirectArgKind::Constant && arg.num_32bit_values == 0) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument,
                    "ExecuteIndirect Constant arg requires num_32bit_values > 0"));
            }
            if (requires_root_signature(arg.kind)) {
                needs_rs = true;
            }
            packed_stride += arg_byte_size(arg);

            D3D12_INDIRECT_ARGUMENT_DESC d{};
            switch (arg.kind) {
                case IndirectArgKind::Draw:
                    d.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
                    break;
                case IndirectArgKind::DrawIndexed:
                    d.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
                    break;
                case IndirectArgKind::Dispatch:
                    d.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
                    break;
                case IndirectArgKind::Constant:
                    d.Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
                    d.Constant.RootParameterIndex = arg.root_parameter_index;
                    d.Constant.DestOffsetIn32BitValues = arg.dest_offset_32bit;
                    d.Constant.Num32BitValuesToSet = arg.num_32bit_values;
                    break;
                case IndirectArgKind::VertexBufferView:
                    d.Type = D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW;
                    d.VertexBuffer.Slot = arg.vb_slot;
                    break;
                case IndirectArgKind::IndexBufferView:
                    d.Type = D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW;
                    break;
                case IndirectArgKind::ConstantBufferView:
                    d.Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW;
                    d.ConstantBufferView.RootParameterIndex = arg.root_parameter_index;
                    break;
                case IndirectArgKind::ShaderResourceView:
                    d.Type = D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW;
                    d.ShaderResourceView.RootParameterIndex = arg.root_parameter_index;
                    break;
                case IndirectArgKind::UnorderedAccessView:
                    d.Type = D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW;
                    d.UnorderedAccessView.RootParameterIndex = arg.root_parameter_index;
                    break;
            }
            d3d_args.push_back(d);
        }
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to allocate indirect argument descriptions"));
    }

    if (static_cast<std::uint64_t>(desc.byte_stride) < packed_stride) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "ExecuteIndirect byte_stride is smaller than packed argument size"));
    }

    ID3D12RootSignature* native_rs = nullptr;
    std::uint64_t rs_hash = 0;
    if (needs_rs) {
        if (!desc.root_signature.is_valid()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "state-changing ExecuteIndirect arguments require a valid root_signature"));
        }
        native_rs = impl_->pipeline_cache.native_root_signature(desc.root_signature);
        if (native_rs == nullptr) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "root_signature handle not found in cache"));
        }
        rs_hash = impl_->pipeline_cache.root_signature_layout_hash(desc.root_signature);
    }

    D3D12_COMMAND_SIGNATURE_DESC cs_desc{};
    cs_desc.ByteStride = desc.byte_stride;
    cs_desc.NumArgumentDescs = static_cast<UINT>(d3d_args.size());
    cs_desc.pArgumentDescs = d3d_args.data();
    cs_desc.NodeMask = 0;

    ComPtr<ID3D12CommandSignature> cmd_sig{};
    const HRESULT hr = impl_->device.native_device()->CreateCommandSignature(
        &cs_desc, needs_rs ? native_rs : nullptr, IID_PPV_ARGS(&cmd_sig));
    if (FAILED(hr)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "ID3D12Device::CreateCommandSignature failed",
            static_cast<std::uint32_t>(hr)));
    }

    const IndirectSignatureHandle h{impl_->next_sig_id.fetch_add(1, std::memory_order_relaxed)};
    {
        std::unique_lock lock{impl_->mutex};
        try {
            impl_->signatures.emplace(
                h.value(),
                Impl::SignatureRecord{
                    .handle = h,
                    .cmd_sig = std::move(cmd_sig),
                    .terminal_kind = desc.args.back().kind,
                    .byte_stride = desc.byte_stride,
                    .root_sig_handle = desc.root_signature,
                    .root_sig_hash = rs_hash,
                    .uses_root_sig = needs_rs,
                });
        } catch (const std::bad_alloc&) {
            lock.unlock();
            cmd_sig.Reset();
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory, "failed to store indirect command signature"));
        }
    }
    return h;
}

core::Status IndirectExecutionManager::validate_execution(
    const IndirectExecutionDesc& exec) const noexcept {
    if (!impl_ || !exec.signature.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid IndirectSignatureHandle"));
    }
    if (exec.max_command_count == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "max_command_count must be > 0"));
    }
    if ((exec.argument_buffer_offset % 4ULL) != 0ULL) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::AlignmentViolation,
            "argument_buffer_offset must be 4-byte aligned"));
    }

    IndirectArgKind term_kind = IndirectArgKind::Draw;
    std::uint32_t stride = 0;
    bool uses_rs = false;
    RootSignatureHandle expected_rs{};
    std::uint64_t expected_rs_hash = 0;
    {
        std::shared_lock lock{impl_->mutex};
        const auto it = impl_->signatures.find(exec.signature.value());
        if (it == impl_->signatures.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "IndirectSignatureHandle not found"));
        }
        term_kind = it->second.terminal_kind;
        stride = it->second.byte_stride;
        uses_rs = it->second.uses_root_sig;
        expected_rs = it->second.root_sig_handle;
        expected_rs_hash = it->second.root_sig_hash;
    }

    // Queue compatibility check.
    if (exec.queue == GpuQueueType::Copy) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "ExecuteIndirect is illegal on Copy queues"));
    }
    if (exec.queue == GpuQueueType::Compute && term_kind != IndirectArgKind::Dispatch) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "Draw/DrawIndexed ExecuteIndirect is illegal on Compute queues"));
    }

    // Root-signature compatibility validation when signature binds root parameters.
    if (uses_rs) {
        if (!exec.bound_root_signature.is_valid()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "ExecuteIndirect requires compatible bound_root_signature"));
        }
        const std::uint64_t bound_hash =
            impl_->pipeline_cache.root_signature_layout_hash(exec.bound_root_signature);
        if (exec.bound_root_signature != expected_rs && bound_hash != expected_rs_hash) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "bound_root_signature does not match ExecuteIndirect command signature"));
        }
    }

    // Argument buffer bounds validation.
    const auto arg_info = impl_->gpu_memory.query_resource(exec.argument_buffer);
    if (!arg_info.has_value() || arg_info->is_texture) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "ExecuteIndirect argument_buffer must be a valid GPU buffer"));
    }
    const auto total_arg_bytes = core::checked_mul(
        static_cast<std::uint64_t>(exec.max_command_count), static_cast<std::uint64_t>(stride));
    if (!total_arg_bytes.has_value()) {
        return std::unexpected(total_arg_bytes.error());
    }
    if (const auto bounds = core::validate_subrange(
            arg_info->size_bytes, exec.argument_buffer_offset, total_arg_bytes.value());
        !bounds.has_value()) {
        return std::unexpected(bounds.error());
    }

    // Optional count buffer validation + non-overlap check.
    if (exec.count_buffer.is_valid()) {
        if ((exec.count_buffer_offset % 4ULL) != 0ULL) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::AlignmentViolation,
                "count_buffer_offset must be 4-byte aligned"));
        }
        const auto cnt_info = impl_->gpu_memory.query_resource(exec.count_buffer);
        if (!cnt_info.has_value() || cnt_info->is_texture) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "ExecuteIndirect count_buffer must be a valid GPU buffer"));
        }
        if (const auto cbounds =
                core::validate_subrange(cnt_info->size_bytes, exec.count_buffer_offset, 4ULL);
            !cbounds.has_value()) {
            return std::unexpected(cbounds.error());
        }
        if (exec.count_buffer == exec.argument_buffer) {
            const std::uint64_t arg_start = exec.argument_buffer_offset;
            const std::uint64_t arg_end = arg_start + total_arg_bytes.value();
            const std::uint64_t cnt_start = exec.count_buffer_offset;
            const std::uint64_t cnt_end = cnt_start + 4ULL;
            if (arg_start < cnt_end && cnt_start < arg_end) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument,
                    "ExecuteIndirect count_buffer range overlaps argument_buffer range"));
            }
        }
    }

    return core::Status{};
}

core::Status IndirectExecutionManager::validate_and_record_indirect(
    const IndirectExecutionDesc& exec,
    ICommandRecorder& recorder,
    SubresourceStateTracker* state_tracker) const noexcept {
    if (const auto v = validate_execution(exec); !v.has_value()) {
        return v;
    }

    ID3D12CommandSignature* const sig = native_signature(exec.signature);
    ID3D12Resource* const arg_res = impl_->gpu_memory.native_resource(exec.argument_buffer);
    ID3D12Resource* const cnt_res =
        exec.count_buffer.is_valid() ? impl_->gpu_memory.native_resource(exec.count_buffer) : nullptr;
    if (sig == nullptr || arg_res == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "indirect signature or argument buffer retired"));
    }

    if (state_tracker != nullptr) {
        if (const auto s1 =
                state_tracker->require_state(arg_res, GpuResourceState::IndirectArgument, exec.queue);
            !s1.has_value()) {
            return s1;
        }
        if (cnt_res != nullptr) {
            if (const auto s2 = state_tracker->require_state(
                    cnt_res, GpuResourceState::IndirectArgument, exec.queue);
                !s2.has_value()) {
                return s2;
            }
        }
        (void)state_tracker->emit_barriers(recorder);
    }

    recorder.execute_indirect(
        sig,
        exec.max_command_count,
        arg_res,
        exec.argument_buffer_offset,
        cnt_res,
        exec.count_buffer_offset);
    return core::Status{};
}

ID3D12CommandSignature* IndirectExecutionManager::native_signature(
    IndirectSignatureHandle h) const noexcept {
    if (!impl_ || !h.is_valid()) {
        return nullptr;
    }
    std::shared_lock lock{impl_->mutex};
    const auto it = impl_->signatures.find(h.value());
    return (it != impl_->signatures.end()) ? it->second.cmd_sig.Get() : nullptr;
}

bool IndirectExecutionManager::is_dispatch_signature(IndirectSignatureHandle h) const noexcept {
    if (!impl_ || !h.is_valid()) {
        return false;
    }
    std::shared_lock lock{impl_->mutex};
    const auto it = impl_->signatures.find(h.value());
    return it != impl_->signatures.end() && it->second.terminal_kind == IndirectArgKind::Dispatch;
}

core::Status IndirectExecutionManager::retire_signature(
    IndirectSignatureHandle h,
    std::span<const memory::FenceDependency> deps) noexcept {
    if (!impl_ || !h.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid IndirectSignatureHandle"));
    }
    Impl::SignatureRecord extracted{};
    {
        std::unique_lock lock{impl_->mutex};
        const auto it = impl_->signatures.find(h.value());
        if (it == impl_->signatures.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "IndirectSignatureHandle not found"));
        }
        extracted = std::move(it->second);
        impl_->signatures.erase(it);
    }

    if (deps.empty()) {
        extracted.cmd_sig.Reset();
        return core::Status{};
    }

    auto restore_or_park = [&](Impl::SignatureRecord&& rec) noexcept {
        std::unique_lock lock{impl_->mutex};
        try {
            impl_->signatures.emplace(h.value(), std::move(rec));
        } catch (...) {
            try {
                impl_->parked_until_shutdown.push_back(std::move(rec.cmd_sig));
            } catch (...) {
                // Keep leaked until process exit rather than freeing an in-flight GPU object.
                (void)rec.cmd_sig.Detach();
            }
        }
    };

    const std::uint64_t key =
        (0xB800'0000'0000'0000ULL) | impl_->next_retire_key.fetch_add(1, std::memory_order_relaxed);
    std::shared_ptr<ComPtr<ID3D12CommandSignature>> holder{};
    try {
        holder = std::make_shared<ComPtr<ID3D12CommandSignature>>(std::move(extracted.cmd_sig));
        auto ret = impl_->retirement.retire(
            key, deps, [holder]() mutable noexcept { holder->Reset(); });
        if (!ret.has_value()) {
            extracted.cmd_sig = std::move(*holder);
            restore_or_park(std::move(extracted));
            return std::unexpected(ret.error());
        }
    } catch (const std::bad_alloc&) {
        if (holder) {
            extracted.cmd_sig = std::move(*holder);
        }
        restore_or_park(std::move(extracted));
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to schedule CommandSignature retirement"));
    }
    return core::Status{};
}

void IndirectExecutionManager::shutdown() noexcept {
    if (impl_) {
        impl_->shutdown_internal();
    }
}

}  // namespace pz::graphics
