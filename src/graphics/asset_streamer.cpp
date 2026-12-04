// SPDX-License-Identifier: GPL-3.0-or-later
#include <pz/graphics/asset_streamer.hpp>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <d3d12.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "pz/core/checked_math.hpp"

namespace pz::graphics {

namespace {

constexpr std::size_t kMaxRetainedTerminalEntries = 512;

[[nodiscard]] std::uint32_t bytes_per_pixel_for_format(std::uint32_t dxgi_format) noexcept {
    switch (dxgi_format) {
        case 28:  // DXGI_FORMAT_R8G8B8A8_UNORM
        case 29:  // DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
        case 87:  // DXGI_FORMAT_B8G8R8A8_UNORM
        case 41:  // DXGI_FORMAT_R32_FLOAT
        case 42:  // DXGI_FORMAT_R32_UINT
            return 4u;
        case 61:  // DXGI_FORMAT_R8_UNORM
            return 1u;
        case 49:  // DXGI_FORMAT_R8G8_UNORM
            return 2u;
        case 10:  // DXGI_FORMAT_R16G16B16A16_FLOAT
            return 8u;
        case 2:   // DXGI_FORMAT_R32G32B32A32_FLOAT
            return 16u;
        default:
            return 4u;
    }
}

[[nodiscard]] std::uint64_t expected_packed_texture_bytes(
    std::uint32_t width,
    std::uint32_t height,
    std::uint16_t mip_levels,
    std::uint16_t array_size,
    std::uint32_t dxgi_format) noexcept {
    const std::uint64_t bpp = bytes_per_pixel_for_format(dxgi_format);
    std::uint64_t slice_bytes = 0;
    for (std::uint16_t m = 0; m < mip_levels; ++m) {
        const std::uint32_t mw = (std::max)(1u, width >> m);
        const std::uint32_t mh = (std::max)(1u, height >> m);
        slice_bytes += static_cast<std::uint64_t>(mw) * static_cast<std::uint64_t>(mh) * bpp;
    }
    return slice_bytes * static_cast<std::uint64_t>(array_size);
}

struct StreamAssetRecord {
    StreamAssetId id{};
    StreamAssetState state{StreamAssetState::Requested};
    StreamPriority priority{StreamPriority::Normal};
    bool is_texture{true};
    bool cancel_requested{false};
    bool upload_in_progress{false};

    GpuTexture2DDesc tex_desc{};
    GpuBufferDesc buf_desc{};
    std::string debug_name{};

    kernel::GuestHandle file_handle{};
    std::uint64_t file_offset{0};
    std::uint64_t expected_bytes{0};
    std::uint64_t required_upload_bytes{0};
    std::vector<SubresourceFootprintInfo> footprints{};

    // Temporary AsyncIoEngine staging buffer (released strictly after acknowledge_and_reclaim)
    kernel::IoRequestId io_req_id{};
    memory::PhysicalAllocationId io_backing{};
    memory::VaHandle io_va_handle{};
    std::byte* io_host_ptr{nullptr};
    std::uint64_t io_mapped_size{0};

    // CPU payload held between CpuDataAvailable and GpuTransferSubmitted
    std::vector<std::byte> cpu_payload{};

    // GPU upload & publication state
    GpuResourceId gpu_resource{};
    CpuDescriptorHandle cpu_srv{};
    GpuDescriptorTableHandle gpu_srv{};
    std::uint64_t copy_fence_epoch{0};
    std::uint64_t staging_bytes_reserved{0};

    core::Error last_error{};
};

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

struct AssetStreamerState {
    D3d12DeviceContext& device;
    GpuMemoryManager& gpu_memory;
    DescriptorSystem& descriptors;
    GpuQueueContext& copy_queue;
    GpuQueueContext& direct_queue;
    CommandContextPool& command_pool;
    memory::RetirementManager& retirement;
    kernel::AsyncIoEngine* async_io{nullptr};
    memory::GuestVaManager* guest_va{nullptr};
    memory::PhysicalMemoryManager* phys_mem{nullptr};
    AssetStreamerConfig config{};

    mutable memory::ContentionMutex mutex{};  // Level 0.35 (ADR-029)
    bool shut_down{false};
    std::uint64_t next_asset_id{1};
    std::uint64_t next_retire_key{0xA55E'0000'0000'0001ULL};

    GpuResourceId fallback_resource{};
    CpuDescriptorHandle fallback_cpu_srv{};
    GpuDescriptorTableHandle fallback_gpu_srv{};

    std::unordered_map<std::uint64_t, StreamAssetRecord> assets{};
    std::deque<std::uint64_t> terminal_history{};

    std::uint64_t staging_bytes_in_use{0};
    std::uint64_t peak_staging_bytes{0};
    std::uint64_t in_flight_io_reads{0};
    std::uint64_t total_requested{0};
    std::uint64_t total_published{0};
    std::uint64_t total_canceled{0};
    std::uint64_t total_evicted{0};
    std::uint64_t total_reclaimed{0};
    std::uint64_t total_failed{0};
    std::uint64_t staging_backpressure_events{0};
    std::uint64_t total_bytes_uploaded{0};

    AssetStreamerState(
        D3d12DeviceContext& dev,
        GpuMemoryManager& mem,
        DescriptorSystem& desc,
        GpuQueueContext& cq,
        GpuQueueContext& dq,
        CommandContextPool& cp,
        memory::RetirementManager& ret,
        kernel::AsyncIoEngine* aio,
        memory::GuestVaManager* gva,
        memory::PhysicalMemoryManager* pm) noexcept
        : device(dev),
          gpu_memory(mem),
          descriptors(desc),
          copy_queue(cq),
          direct_queue(dq),
          command_pool(cp),
          retirement(ret),
          async_io(aio),
          guest_va(gva),
          phys_mem(pm) {}

    void record_terminal_unlocked(std::uint64_t id) noexcept {
        try {
            terminal_history.push_back(id);
            while (terminal_history.size() > kMaxRetainedTerminalEntries) {
                const std::uint64_t old_id = terminal_history.front();
                terminal_history.pop_front();
                auto it = assets.find(old_id);
                if (it != assets.end() &&
                    (it->second.state == StreamAssetState::Reclaimed ||
                     it->second.state == StreamAssetState::FailedOrCanceled)) {
                    assets.erase(it);
                }
            }
        } catch (...) {
        }
    }

    void release_io_va_buffer(
        memory::VaHandle va_h,
        memory::PhysicalAllocationId backing,
        std::uint64_t mapped_size) noexcept {
        if (va_h.is_valid() && guest_va != nullptr) {
            (void)guest_va->unmap_range(va_h, core::ByteSize{0}, core::ByteSize{mapped_size});
            (void)guest_va->release(va_h);
        }
        if (backing.is_valid() && phys_mem != nullptr) {
            (void)phys_mem->release(backing);
        }
    }

    [[nodiscard]] core::Status create_fallback_checkerboard() noexcept {
        const std::uint32_t sz = (std::max)(16u, config.fallback_texture_size);
        GpuTexture2DDesc td{};
        td.width = sz;
        td.height = sz;
        td.dxgi_format = 28;  // DXGI_FORMAT_R8G8B8A8_UNORM
        td.mip_levels = 1;
        td.array_size = 1;
        td.debug_name = "asset_streamer_fallback_checkerboard";

        SubresourceFootprintInfo fp{};
        auto bytes_res = gpu_memory.query_texture_footprints(
            td, std::span<SubresourceFootprintInfo>{&fp, 1});
        if (!bytes_res.has_value()) {
            return std::unexpected(bytes_res.error());
        }

        auto tex_res = gpu_memory.create_texture_2d(td);
        if (!tex_res.has_value()) {
            return std::unexpected(tex_res.error());
        }
        fallback_resource = *tex_res;

        auto slice_res = gpu_memory.allocate_upload_slice(*bytes_res, 512);
        if (!slice_res.has_value()) {
            return std::unexpected(slice_res.error());
        }

        const std::uint32_t tile = (std::max)(4u, sz / 8u);
        for (std::uint32_t y = 0; y < sz; ++y) {
            auto* dst = reinterpret_cast<std::uint8_t*>(
                slice_res->mapped_cpu_ptr + static_cast<std::size_t>(y) * fp.row_pitch);
            for (std::uint32_t x = 0; x < sz; ++x) {
                const bool bright = (((x / tile) ^ (y / tile)) & 1u) == 0u;
                dst[x * 4u + 0u] = bright ? 232u : 40u;
                dst[x * 4u + 1u] = bright ? 44u : 44u;
                dst[x * 4u + 2u] = bright ? 196u : 56u;
                dst[x * 4u + 3u] = 255u;
            }
        }

        auto lease = command_pool.acquire_context(GpuQueueType::Copy, false);
        if (!lease.has_value()) {
            return std::unexpected(lease.error());
        }

        ID3D12Resource* dst_tex = gpu_memory.native_resource(fallback_resource);
        D3D12_TEXTURE_COPY_LOCATION dst_loc{};
        dst_loc.pResource = dst_tex;
        dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst_loc.SubresourceIndex = 0;

        D3D12_TEXTURE_COPY_LOCATION src_loc{};
        src_loc.pResource = slice_res->upload_resource;
        src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src_loc.PlacedFootprint.Offset = slice_res->offset + fp.offset;
        src_loc.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        src_loc.PlacedFootprint.Footprint.Width = fp.width;
        src_loc.PlacedFootprint.Footprint.Height = fp.height;
        src_loc.PlacedFootprint.Footprint.Depth = 1;
        src_loc.PlacedFootprint.Footprint.RowPitch = fp.row_pitch;

        lease->recorder().copy_texture_region(dst_loc, 0, 0, 0, src_loc, nullptr);
        auto tk = command_pool.submit_and_recycle(std::move(*lease), copy_queue);
        if (!tk.has_value()) {
            return std::unexpected(tk.error());
        }
        const memory::FenceDependency dep{copy_queue.domain_id(), tk->epoch};
        gpu_memory.seal_upload_slice(
            slice_res->slice_token, std::span<const memory::FenceDependency>{&dep, 1});
        if (auto wait_st = copy_queue.wait_for_epoch_cpu(tk->epoch); !wait_st.has_value()) {
            return wait_st;
        }
        gpu_memory.reclaim_completed_uploads();

        auto cpu_res = descriptors.allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
        if (!cpu_res.has_value()) {
            return std::unexpected(cpu_res.error());
        }
        fallback_cpu_srv = *cpu_res;

        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels = 1;
        if (auto st = descriptors.create_texture2d_srv(fallback_cpu_srv, dst_tex, srv);
            !st.has_value()) {
            return st;
        }

        auto gpu_res = descriptors.allocate_persistent_gpu_range(DescriptorHeapKind::CbvSrvUav, 1);
        if (!gpu_res.has_value()) {
            return std::unexpected(gpu_res.error());
        }
        fallback_gpu_srv = *gpu_res;

        return descriptors.copy_to_persistent_gpu_slot(
            DescriptorHeapKind::CbvSrvUav, fallback_gpu_srv, 0, fallback_cpu_srv);
    }
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

}  // namespace

struct AssetStreamer::Impl {
    std::shared_ptr<AssetStreamerState> st{};
};

void AssetStreamer::ImplDeleter::operator()(Impl* p) const noexcept {
    delete p;
}

AssetStreamer::AssetStreamer(std::unique_ptr<Impl, ImplDeleter> impl) noexcept
    : impl_(std::move(impl)) {}

AssetStreamer::~AssetStreamer() noexcept {
    (void)shutdown();
}

core::Result<std::unique_ptr<AssetStreamer>> AssetStreamer::create(
    D3d12DeviceContext& device,
    GpuMemoryManager& gpu_memory,
    DescriptorSystem& descriptors,
    GpuQueueContext& copy_queue,
    GpuQueueContext& direct_queue,
    CommandContextPool& command_pool,
    memory::RetirementManager& retirement,
    kernel::AsyncIoEngine* async_io,
    memory::GuestVaManager* guest_va,
    memory::PhysicalMemoryManager* phys_mem,
    const AssetStreamerConfig& config) noexcept {
    if (config.max_staging_bytes == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "AssetStreamerConfig::max_staging_bytes must be non-zero"));
    }
    try {
        auto state = std::make_shared<AssetStreamerState>(
            device,
            gpu_memory,
            descriptors,
            copy_queue,
            direct_queue,
            command_pool,
            retirement,
            async_io,
            guest_va,
            phys_mem);
        state->config = config;
        if (state->config.max_concurrent_io_reads == 0) {
            state->config.max_concurrent_io_reads = 1;
        }
        if (state->config.max_uploads_per_pump == 0) {
            state->config.max_uploads_per_pump = 1;
        }

        if (auto fb_st = state->create_fallback_checkerboard(); !fb_st.has_value()) {
            return std::unexpected(fb_st.error());
        }

        std::unique_ptr<Impl, ImplDeleter> impl(new Impl{std::move(state)});
        return std::unique_ptr<AssetStreamer>(new AssetStreamer(std::move(impl)));
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "out of memory creating AssetStreamer"));
    }
}

core::Result<StreamAssetId> AssetStreamer::request_texture_stream(
    StreamTextureDesc desc) noexcept {
    if (!impl_ || !impl_->st) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "AssetStreamer is shut down"));
    }
    auto& s = *impl_->st;

    if (desc.width == 0 || desc.height == 0 || desc.mip_levels == 0 || desc.array_size == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "StreamTextureDesc requires non-zero dimensions, mip_levels, and array_size"));
    }

    const bool from_file = desc.file_handle.is_valid();
    if (from_file && (s.async_io == nullptr || s.guest_va == nullptr || s.phys_mem == nullptr)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "file-backed streaming requires AsyncIoEngine, GuestVaManager, and PhysicalMemoryManager"));
    }

    const std::uint64_t expected_packed = expected_packed_texture_bytes(
        desc.width, desc.height, desc.mip_levels, desc.array_size, desc.dxgi_format);
    if (!from_file && desc.inline_payload.size() < expected_packed) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "StreamTextureDesc::inline_payload is smaller than required packed mip chain"));
    }
    if (from_file) {
        const std::uint64_t req_bytes = desc.byte_count > 0 ? desc.byte_count : expected_packed;
        if (req_bytes < expected_packed) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "StreamTextureDesc::byte_count is smaller than required packed mip chain"));
        }
        desc.byte_count = req_bytes;
    }

    GpuTexture2DDesc td{};
    td.width = desc.width;
    td.height = desc.height;
    td.dxgi_format = desc.dxgi_format;
    td.mip_levels = desc.mip_levels;
    td.array_size = desc.array_size;

    const std::size_t sub_count =
        static_cast<std::size_t>(desc.mip_levels) * static_cast<std::size_t>(desc.array_size);
    std::vector<SubresourceFootprintInfo> fps;
    try {
        fps.resize(sub_count);
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "out of memory allocating texture footprint vector"));
    }

    auto upload_bytes_res = s.gpu_memory.query_texture_footprints(td, fps);
    if (!upload_bytes_res.has_value()) {
        return std::unexpected(upload_bytes_res.error());
    }
    if (*upload_bytes_res > s.config.max_staging_bytes) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "single texture upload exceeds AssetStreamerConfig::max_staging_bytes"));
    }

    std::lock_guard lock(s.mutex);
    if (s.shut_down) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "AssetStreamer is shut down"));
    }

    try {
        const StreamAssetId id{s.next_asset_id++};
        StreamAssetRecord rec{};
        rec.id = id;
        rec.state = StreamAssetState::Requested;
        rec.priority = desc.priority;
        rec.is_texture = true;
        rec.tex_desc = td;
        rec.debug_name = std::move(desc.debug_name);
        rec.tex_desc.debug_name = rec.debug_name;
        rec.file_handle = desc.file_handle;
        rec.file_offset = desc.file_offset;
        rec.expected_bytes = from_file ? desc.byte_count : expected_packed;
        rec.required_upload_bytes = *upload_bytes_res;
        rec.footprints = std::move(fps);
        if (!from_file) {
            rec.cpu_payload = std::move(desc.inline_payload);
        }

        s.assets.emplace(id.value(), std::move(rec));
        ++s.total_requested;
        return id;
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "out of memory registering StreamAssetRecord"));
    }
}

core::Result<StreamAssetId> AssetStreamer::request_buffer_stream(
    StreamBufferDesc desc) noexcept {
    if (!impl_ || !impl_->st) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "AssetStreamer is shut down"));
    }
    auto& s = *impl_->st;

    if (desc.size_bytes == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "StreamBufferDesc::size_bytes must be non-zero"));
    }
    const bool from_file = desc.file_handle.is_valid();
    if (from_file && (s.async_io == nullptr || s.guest_va == nullptr || s.phys_mem == nullptr)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "file-backed streaming requires AsyncIoEngine, GuestVaManager, and PhysicalMemoryManager"));
    }
    if (!from_file && desc.inline_payload.size() < desc.size_bytes) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "StreamBufferDesc::inline_payload is smaller than size_bytes"));
    }
    if (desc.size_bytes > s.config.max_staging_bytes) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "single buffer upload exceeds AssetStreamerConfig::max_staging_bytes"));
    }

    std::lock_guard lock(s.mutex);
    if (s.shut_down) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "AssetStreamer is shut down"));
    }

    try {
        const StreamAssetId id{s.next_asset_id++};
        StreamAssetRecord rec{};
        rec.id = id;
        rec.state = StreamAssetState::Requested;
        rec.priority = desc.priority;
        rec.is_texture = false;
        rec.buf_desc.size = core::ByteSize{desc.size_bytes};
        rec.buf_desc.domain = GpuHeapDomain::DefaultDeviceLocal;
        rec.buf_desc.allow_uav = desc.allow_uav;
        rec.buf_desc.use_placed_suballocation = true;
        rec.debug_name = std::move(desc.debug_name);
        rec.buf_desc.debug_name = rec.debug_name;
        rec.file_handle = desc.file_handle;
        rec.file_offset = desc.file_offset;
        rec.expected_bytes = desc.size_bytes;
        rec.required_upload_bytes = desc.size_bytes;
        if (!from_file) {
            rec.cpu_payload = std::move(desc.inline_payload);
        }

        s.assets.emplace(id.value(), std::move(rec));
        ++s.total_requested;
        return id;
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "out of memory registering buffer StreamAssetRecord"));
    }
}

core::Status AssetStreamer::cancel_stream(StreamAssetId id) noexcept {
    if (!impl_ || !impl_->st) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "AssetStreamer is shut down"));
    }
    auto& s = *impl_->st;

    kernel::IoRequestId io_to_cancel{};
    bool should_evict_published = false;
    {
        std::lock_guard lock(s.mutex);
        auto it = s.assets.find(id.value());
        if (it == s.assets.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "StreamAssetId not found"));
        }
        auto& rec = it->second;
        if (rec.state == StreamAssetState::Reclaimed ||
            rec.state == StreamAssetState::FailedOrCanceled ||
            rec.state == StreamAssetState::Retiring) {
            return {};
        }

        rec.cancel_requested = true;
        if (rec.state == StreamAssetState::Requested ||
            rec.state == StreamAssetState::CpuDataAvailable ||
            (rec.state == StreamAssetState::UploadPending && !rec.upload_in_progress)) {
            rec.cpu_payload.clear();
            rec.cpu_payload.shrink_to_fit();
            rec.state = StreamAssetState::FailedOrCanceled;
            rec.last_error = core::Error::make(core::ErrorCategory::InvalidState, "stream canceled");
            ++s.total_canceled;
            s.record_terminal_unlocked(id.value());
            return {};
        }
        if (rec.state == StreamAssetState::UploadPending && rec.upload_in_progress) {
            // Phase 4 holds staging budget unlocked; let it observe cancel_requested cleanly.
            return {};
        }
        if (rec.state == StreamAssetState::Reading) {
            io_to_cancel = rec.io_req_id;
            // Exit lock scope so async_io->cancel_request runs outside s.mutex!
        } else if (rec.state == StreamAssetState::GpuTransferSubmitted) {
            // Wait for Copy fence completion in pump(), then retire & mark FailedOrCanceled.
            return {};
        } else {
            should_evict_published = true;
        }
    }

    if (io_to_cancel.is_valid() && s.async_io != nullptr) {
        (void)s.async_io->cancel_request(io_to_cancel);
        return {};
    }
    if (should_evict_published) {
        return evict_asset(id, {});
    }
    return {};
}

core::Status AssetStreamer::evict_asset(
    StreamAssetId id,
    std::span<const memory::FenceDependency> active_render_deps) noexcept {
    if (!impl_ || !impl_->st) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "AssetStreamer is shut down"));
    }
    auto& s = *impl_->st;

    GpuResourceId res_to_retire{};
    GpuDescriptorTableHandle gpu_desc_to_retire{};
    CpuDescriptorHandle cpu_desc_to_free{};
    std::uint64_t copy_epoch = 0;
    std::uint64_t staging_reserved = 0;
    std::uint64_t retire_key = 0;
    kernel::IoRequestId io_to_cancel{};
    bool needs_retire = false;
    {
        std::lock_guard lock(s.mutex);
        auto it = s.assets.find(id.value());
        if (it == s.assets.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "StreamAssetId not found for eviction"));
        }
        auto& rec = it->second;
        if (rec.state == StreamAssetState::Reclaimed ||
            rec.state == StreamAssetState::Retiring ||
            rec.state == StreamAssetState::FailedOrCanceled) {
            return {};
        }
        if (rec.state == StreamAssetState::Requested ||
            rec.state == StreamAssetState::CpuDataAvailable ||
            (rec.state == StreamAssetState::UploadPending && !rec.upload_in_progress)) {
            rec.cpu_payload.clear();
            rec.cpu_payload.shrink_to_fit();
            rec.state = StreamAssetState::Reclaimed;
            ++s.total_evicted;
            ++s.total_reclaimed;
            s.record_terminal_unlocked(id.value());
            return {};
        }
        if (rec.state == StreamAssetState::UploadPending && rec.upload_in_progress) {
            rec.cancel_requested = true;
            return {};
        }
        if (rec.state == StreamAssetState::Reading) {
            rec.cancel_requested = true;
            io_to_cancel = rec.io_req_id;
            // Exit lock scope so async_io->cancel_request runs outside s.mutex!
        } else {
            // Immediately hide from get_descriptor_or_fallback() by moving to Retiring!
            rec.state = StreamAssetState::Retiring;
            res_to_retire = rec.gpu_resource;
            gpu_desc_to_retire = rec.gpu_srv;
            cpu_desc_to_free = rec.cpu_srv;
            copy_epoch = rec.copy_fence_epoch;
            staging_reserved = rec.staging_bytes_reserved;
            rec.staging_bytes_reserved = 0;
            rec.gpu_resource = GpuResourceId{};
            rec.gpu_srv = GpuDescriptorTableHandle{};
            rec.cpu_srv = CpuDescriptorHandle{};
            retire_key = s.next_retire_key++;
            ++s.total_evicted;
            needs_retire = true;
        }
    }

    if (io_to_cancel.is_valid() && s.async_io != nullptr) {
        (void)s.async_io->cancel_request(io_to_cancel);
        return {};
    }
    if (!needs_retire) {
        return {};
    }

    std::vector<memory::FenceDependency> deps;
    try {
        deps.assign(active_render_deps.begin(), active_render_deps.end());
        if (copy_epoch > 0) {
            deps.push_back(memory::FenceDependency{s.copy_queue.domain_id(), copy_epoch});
        }
        const std::uint64_t dq_ep = s.direct_queue.last_submitted_epoch();
        if (dq_ep > 0) {
            deps.push_back(memory::FenceDependency{s.direct_queue.domain_id(), dq_ep});
        }
    } catch (...) {
        // Fallback synchronous wait so we never prematurely free in-flight resources.
        if (copy_epoch > 0) {
            (void)s.copy_queue.wait_for_epoch_cpu(copy_epoch);
        }
        (void)s.direct_queue.wait_for_idle_cpu();
        deps.clear();
    }

    if (res_to_retire.is_valid()) {
        (void)s.gpu_memory.retire_resource(res_to_retire, deps);
    }
    if (gpu_desc_to_retire.is_valid()) {
        (void)s.descriptors.retire_persistent_gpu_range(
            DescriptorHeapKind::CbvSrvUav, gpu_desc_to_retire, deps);
    }

    std::weak_ptr<AssetStreamerState> weak_st = impl_->st;
    const std::uint64_t raw_id = id.value();
    auto ret_st = s.retirement.retire(
        retire_key,
        deps,
        [weak_st, raw_id, cpu_desc_to_free, staging_reserved]() noexcept {
            auto st = weak_st.lock();
            if (!st) {
                return;
            }
            if (cpu_desc_to_free.is_valid()) {
                (void)st->descriptors.free_cpu_descriptor(cpu_desc_to_free);
            }
            std::lock_guard lock(st->mutex);
            if (staging_reserved > 0) {
                st->staging_bytes_in_use = (st->staging_bytes_in_use >= staging_reserved)
                                               ? (st->staging_bytes_in_use - staging_reserved)
                                               : 0;
            }
            auto it = st->assets.find(raw_id);
            if (it != st->assets.end() && it->second.state == StreamAssetState::Retiring) {
                it->second.state = StreamAssetState::Reclaimed;
                ++st->total_reclaimed;
                st->record_terminal_unlocked(raw_id);
            }
        });
    if (!ret_st.has_value()) {
        // Complete synchronously if retirement registration failed (e.g. OOM).
        if (copy_epoch > 0) {
            (void)s.copy_queue.wait_for_epoch_cpu(copy_epoch);
        }
        (void)s.direct_queue.wait_for_idle_cpu();
        if (cpu_desc_to_free.is_valid()) {
            (void)s.descriptors.free_cpu_descriptor(cpu_desc_to_free);
        }
        std::lock_guard lock(s.mutex);
        if (staging_reserved > 0) {
            s.staging_bytes_in_use = (s.staging_bytes_in_use >= staging_reserved)
                                         ? (s.staging_bytes_in_use - staging_reserved)
                                         : 0;
        }
        auto it = s.assets.find(raw_id);
        if (it != s.assets.end() && it->second.state == StreamAssetState::Retiring) {
            it->second.state = StreamAssetState::Reclaimed;
            ++s.total_reclaimed;
            s.record_terminal_unlocked(raw_id);
        }
    }
    return {};
}

core::Status AssetStreamer::pump() noexcept {
    if (!impl_ || !impl_->st) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "AssetStreamer is shut down"));
    }
    auto& s = *impl_->st;

    // -------------------------------------------------------------------------
    // Phase 1: Dispatch Requested -> Reading (file I/O) or -> UploadPending (inline)
    // -------------------------------------------------------------------------
    struct IoDispatchItem {
        std::uint64_t id{0};
        kernel::GuestHandle file_handle{};
        std::uint64_t file_offset{0};
        std::uint64_t expected_bytes{0};
        StreamPriority priority{StreamPriority::Normal};
    };
    std::vector<IoDispatchItem> to_dispatch_io;
    {
        std::lock_guard lock(s.mutex);
        if (s.shut_down) {
            return {};
        }
        std::vector<std::uint64_t> requested_ids;
        for (const auto& [k, rec] : s.assets) {
            if (rec.state == StreamAssetState::Requested) {
                requested_ids.push_back(k);
            }
        }
        std::sort(requested_ids.begin(), requested_ids.end(), [&](std::uint64_t a, std::uint64_t b) {
            const auto& ra = s.assets.at(a);
            const auto& rb = s.assets.at(b);
            if (ra.priority != rb.priority) {
                return static_cast<std::uint8_t>(ra.priority) >
                       static_cast<std::uint8_t>(rb.priority);
            }
            return a < b;
        });

        for (std::uint64_t raw_id : requested_ids) {
            auto& rec = s.assets.at(raw_id);
            if (!rec.file_handle.is_valid()) {
                // Inline payload walks Requested -> Reading -> CpuDataAvailable -> UploadPending
                rec.state = StreamAssetState::Reading;
                rec.state = StreamAssetState::CpuDataAvailable;
                rec.state = StreamAssetState::UploadPending;
            } else if (s.in_flight_io_reads < s.config.max_concurrent_io_reads) {
                to_dispatch_io.push_back(IoDispatchItem{
                    raw_id, rec.file_handle, rec.file_offset, rec.expected_bytes, rec.priority});
                rec.state = StreamAssetState::Reading;
                ++s.in_flight_io_reads;
            }
        }
    }

    for (const auto& item : to_dispatch_io) {
        const auto aligned_sz = core::align_up(item.expected_bytes, 65536ULL).value_or(65536ULL);
        auto backing = s.phys_mem->allocate(memory::PhysicalBackingDesc{
            core::ByteSize{aligned_sz},
            platform::vm::PageAccess::ReadWrite,
            memory::BackingDomain::HostRamSection,
            false});
        auto va_h = s.guest_va->reserve(memory::VaReserveParams{
            core::ByteSize{aligned_sz}, core::GuestVirtAddr{0}, 65536ULL});

        core::Error fail_err{};
        bool ok = false;
        kernel::IoRequestId req_id{};
        std::byte* host_ptr = nullptr;

        if (!backing.has_value()) {
            fail_err = backing.error();
        } else if (!va_h.has_value()) {
            fail_err = va_h.error();
            (void)s.phys_mem->release(*backing);
        } else {
            auto map_st = s.guest_va->map_physical(
                *va_h, core::ByteSize{0}, core::ByteSize{aligned_sz}, *backing, core::ByteSize{0},
                platform::vm::PageAccess::ReadWrite);
            auto info = s.guest_va->query_allocation(*va_h);
            if (!map_st.has_value() || !info.has_value()) {
                fail_err = !map_st.has_value() ? map_st.error() : info.error();
                (void)s.guest_va->release(*va_h);
                (void)s.phys_mem->release(*backing);
            } else {
                host_ptr = static_cast<std::byte*>(info->host_base.as_ptr());
                kernel::AsyncReadRequest req{};
                req.file_handle = item.file_handle;
                req.dest_va_handle = *va_h;
                req.dest_guest_addr = info->guest_base;
                req.byte_count = core::ByteSize{item.expected_bytes};
                req.file_offset = item.file_offset;
                req.priority = static_cast<kernel::IoPriority>(item.priority);
                req.auto_reclaim = false;
                auto sub_res = s.async_io->submit_read(std::move(req));
                if (!sub_res.has_value()) {
                    fail_err = sub_res.error();
                    s.release_io_va_buffer(*va_h, *backing, aligned_sz);
                } else {
                    req_id = *sub_res;
                    ok = true;
                }
            }
        }

        std::lock_guard lock(s.mutex);
        auto it = s.assets.find(item.id);
        if (it == s.assets.end()) {
            continue;
        }
        auto& rec = it->second;
        if (!ok) {
            if (s.in_flight_io_reads > 0) {
                --s.in_flight_io_reads;
            }
            rec.state = StreamAssetState::FailedOrCanceled;
            rec.last_error = fail_err;
            ++s.total_failed;
            s.record_terminal_unlocked(item.id);
        } else {
            rec.io_req_id = req_id;
            rec.io_backing = *backing;
            rec.io_va_handle = *va_h;
            rec.io_host_ptr = host_ptr;
            rec.io_mapped_size = aligned_sz;
            if (rec.cancel_requested) {
                (void)s.async_io->cancel_request(req_id);
            }
        }
    }

    // -------------------------------------------------------------------------
    // Phase 2: Harvest completed AsyncIoEngine reads (Reading -> CpuDataAvailable -> UploadPending)
    // -------------------------------------------------------------------------
    struct IoPollItem {
        std::uint64_t id{0};
        kernel::IoRequestId req_id{};
        memory::VaHandle va_h{};
        memory::PhysicalAllocationId backing{};
        std::byte* host_ptr{nullptr};
        std::uint64_t mapped_size{0};
        std::uint64_t expected_bytes{0};
    };
    std::vector<IoPollItem> reading_items;
    {
        std::lock_guard lock(s.mutex);
        for (const auto& [k, rec] : s.assets) {
            if (rec.state == StreamAssetState::Reading && rec.io_req_id.is_valid()) {
                reading_items.push_back(IoPollItem{
                    k, rec.io_req_id, rec.io_va_handle, rec.io_backing,
                    rec.io_host_ptr, rec.io_mapped_size, rec.expected_bytes});
            }
        }
    }

    for (const auto& item : reading_items) {
        if (s.async_io == nullptr) {
            break;
        }
        auto st_res = s.async_io->query_state(item.req_id);
        if (!st_res.has_value() || *st_res != kernel::IoRequestState::TerminalCompleted) {
            continue;
        }
        auto comp_res = s.async_io->query_completion(item.req_id);
        if (!comp_res.has_value() &&
            comp_res.error().category == core::ErrorCategory::InvalidState) {
            // Transient IOCP completion-record visibility race; retry cleanly on next pump().
            continue;
        }

        std::vector<std::byte> copied;
        bool read_ok = false;
        bool was_canceled = false;
        core::Error err{};

        if (comp_res.has_value() && comp_res->status.has_value() && !comp_res->was_cancelled &&
            comp_res->bytes_transferred >= item.expected_bytes && item.host_ptr != nullptr) {
            try {
                copied.resize(static_cast<std::size_t>(item.expected_bytes));
                std::memcpy(copied.data(), item.host_ptr, static_cast<std::size_t>(item.expected_bytes));
                read_ok = true;
            } catch (...) {
                err = core::Error::make(core::ErrorCategory::OutOfMemory, "OOM copying streamed payload");
            }
        } else {
            was_canceled = comp_res.has_value() && comp_res->was_cancelled;
            if (!comp_res.has_value()) {
                err = comp_res.error();
            } else if (!comp_res->status.has_value()) {
                err = comp_res->status.error();
            } else if (was_canceled) {
                err = core::Error::make(core::ErrorCategory::InvalidState, "async read canceled");
            } else {
                err = core::Error::make(core::ErrorCategory::PlatformWin32, "short async file read for asset");
            }
        }

        (void)s.async_io->acknowledge_and_reclaim(item.req_id);
        s.release_io_va_buffer(item.va_h, item.backing, item.mapped_size);

        std::lock_guard lock(s.mutex);
        if (s.in_flight_io_reads > 0) {
            --s.in_flight_io_reads;
        }
        auto it = s.assets.find(item.id);
        if (it == s.assets.end()) {
            continue;
        }
        auto& rec = it->second;
        rec.io_req_id = kernel::IoRequestId{};
        rec.io_va_handle = memory::VaHandle{};
        rec.io_backing = memory::PhysicalAllocationId{};
        rec.io_host_ptr = nullptr;
        rec.io_mapped_size = 0;

        if (rec.cancel_requested || was_canceled) {
            rec.state = StreamAssetState::FailedOrCanceled;
            rec.last_error = core::Error::make(core::ErrorCategory::InvalidState, "stream canceled");
            ++s.total_canceled;
            s.record_terminal_unlocked(item.id);
        } else if (!read_ok) {
            rec.state = StreamAssetState::FailedOrCanceled;
            rec.last_error = err;
            ++s.total_failed;
            s.record_terminal_unlocked(item.id);
        } else {
            rec.cpu_payload = std::move(copied);
            rec.state = StreamAssetState::CpuDataAvailable;
            rec.state = StreamAssetState::UploadPending;
        }
    }

    // -------------------------------------------------------------------------
    // Phase 3: Promote completed Copy-queue uploads -> GpuResourceAvailable -> DescriptorPublished
    // -------------------------------------------------------------------------
    auto copy_done_res = s.copy_queue.poll_completed_epoch();
    if (!copy_done_res.has_value()) {
        return std::unexpected(copy_done_res.error());
    }
    const std::uint64_t completed_copy = *copy_done_res;
    s.gpu_memory.reclaim_completed_uploads();

    struct ReadyToPublishItem {
        std::uint64_t id{0};
        bool is_texture{true};
        bool canceled{false};
        GpuResourceId gpu_resource{};
        GpuTexture2DDesc tex_desc{};
        GpuBufferDesc buf_desc{};
    };
    std::vector<ReadyToPublishItem> ready_items;
    {
        std::lock_guard lock(s.mutex);
        for (auto& [k, rec] : s.assets) {
            if (rec.state == StreamAssetState::GpuTransferSubmitted &&
                completed_copy >= rec.copy_fence_epoch) {
                if (s.staging_bytes_in_use >= rec.staging_bytes_reserved) {
                    s.staging_bytes_in_use -= rec.staging_bytes_reserved;
                } else {
                    s.staging_bytes_in_use = 0;
                }
                rec.staging_bytes_reserved = 0;
                rec.state = StreamAssetState::GpuResourceAvailable;
                ready_items.push_back(ReadyToPublishItem{
                    k, rec.is_texture, rec.cancel_requested, rec.gpu_resource, rec.tex_desc, rec.buf_desc});
            }
        }
    }

    for (const auto& item : ready_items) {
        if (item.canceled) {
            if (item.gpu_resource.is_valid()) {
                (void)s.gpu_memory.retire_resource(item.gpu_resource, {});
            }
            std::lock_guard lock(s.mutex);
            auto it = s.assets.find(item.id);
            if (it != s.assets.end()) {
                it->second.gpu_resource = GpuResourceId{};
                it->second.state = StreamAssetState::FailedOrCanceled;
                ++s.total_canceled;
                s.record_terminal_unlocked(item.id);
            }
            continue;
        }

        ID3D12Resource* native_res = s.gpu_memory.native_resource(item.gpu_resource);
        auto cpu_res = s.descriptors.allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
        core::Status desc_st{};
        GpuDescriptorTableHandle gpu_handle{};

        if (!cpu_res.has_value()) {
            desc_st = std::unexpected(cpu_res.error());
        } else if (native_res == nullptr) {
            desc_st = std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "GPU resource missing when publishing streamed asset descriptor"));
        } else {
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
            srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            if (item.is_texture) {
                srv.Format = static_cast<DXGI_FORMAT>(item.tex_desc.dxgi_format);
                if (item.tex_desc.array_size > 1) {
                    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                    srv.Texture2DArray.MostDetailedMip = 0;
                    srv.Texture2DArray.MipLevels = item.tex_desc.mip_levels;
                    srv.Texture2DArray.FirstArraySlice = 0;
                    srv.Texture2DArray.ArraySize = item.tex_desc.array_size;
                } else {
                    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                    srv.Texture2D.MostDetailedMip = 0;
                    srv.Texture2D.MipLevels = item.tex_desc.mip_levels;
                }
                desc_st = s.descriptors.create_texture2d_srv(*cpu_res, native_res, srv);
            } else {
                srv.Format = DXGI_FORMAT_R32_TYPELESS;
                srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                srv.Buffer.FirstElement = 0;
                srv.Buffer.NumElements = static_cast<UINT>(
                    (std::max)(std::uint64_t{1}, item.buf_desc.size.value() / 4ULL));
                srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                desc_st = s.descriptors.create_buffer_srv(*cpu_res, native_res, srv);
            }

            if (desc_st.has_value()) {
                auto gpu_res = s.descriptors.allocate_persistent_gpu_range(
                    DescriptorHeapKind::CbvSrvUav, 1);
                if (!gpu_res.has_value()) {
                    desc_st = std::unexpected(gpu_res.error());
                } else {
                    gpu_handle = *gpu_res;
                    desc_st = s.descriptors.copy_to_persistent_gpu_slot(
                        DescriptorHeapKind::CbvSrvUav, gpu_handle, 0, *cpu_res);
                }
            }
        }

        if (!desc_st.has_value()) {
            if (gpu_handle.is_valid()) {
                (void)s.descriptors.retire_persistent_gpu_range(
                    DescriptorHeapKind::CbvSrvUav, gpu_handle, {});
            }
            if (cpu_res.has_value()) {
                (void)s.descriptors.free_cpu_descriptor(*cpu_res);
            }
            if (item.gpu_resource.is_valid()) {
                (void)s.gpu_memory.retire_resource(item.gpu_resource, {});
            }
            std::lock_guard lock(s.mutex);
            auto it = s.assets.find(item.id);
            if (it != s.assets.end()) {
                it->second.gpu_resource = GpuResourceId{};
                it->second.state = StreamAssetState::FailedOrCanceled;
                it->second.last_error = desc_st.error();
                ++s.total_failed;
                s.record_terminal_unlocked(item.id);
            }
            continue;
        }

        bool published = false;
        {
            std::lock_guard lock(s.mutex);
            auto it = s.assets.find(item.id);
            if (it != s.assets.end() &&
                it->second.state == StreamAssetState::GpuResourceAvailable &&
                !it->second.cancel_requested) {
                it->second.cpu_srv = *cpu_res;
                it->second.gpu_srv = gpu_handle;
                // ONLY NOW becomes visible via get_descriptor_or_fallback()! (ADR-029)
                it->second.state = StreamAssetState::DescriptorPublished;
                ++s.total_published;
                published = true;
            }
        }
        if (!published) {
            // Concurrent eviction/cancel/shutdown occurred while unlocked: never leak descriptors!
            if (gpu_handle.is_valid()) {
                (void)s.descriptors.retire_persistent_gpu_range(
                    DescriptorHeapKind::CbvSrvUav, gpu_handle, {});
            }
            if (cpu_res.has_value()) {
                (void)s.descriptors.free_cpu_descriptor(*cpu_res);
            }
        }
    }

    // -------------------------------------------------------------------------
    // Phase 4: Schedule UploadPending -> GpuTransferSubmitted (Priority + Bounded Staging)
    // -------------------------------------------------------------------------
    std::vector<std::uint64_t> upload_candidates;
    {
        std::lock_guard lock(s.mutex);
        for (const auto& [k, rec] : s.assets) {
            if (rec.state == StreamAssetState::UploadPending &&
                !rec.cancel_requested && !rec.upload_in_progress) {
                upload_candidates.push_back(k);
            }
        }
        std::sort(upload_candidates.begin(), upload_candidates.end(), [&](std::uint64_t a, std::uint64_t b) {
            const auto& ra = s.assets.at(a);
            const auto& rb = s.assets.at(b);
            if (ra.priority != rb.priority) {
                return static_cast<std::uint8_t>(ra.priority) >
                       static_cast<std::uint8_t>(rb.priority);
            }
            return a < b;
        });
    }

    std::uint32_t uploads_dispatched = 0;
    for (std::uint64_t raw_id : upload_candidates) {
        if (uploads_dispatched >= s.config.max_uploads_per_pump) {
            break;
        }

        bool is_texture = true;
        GpuTexture2DDesc td{};
        GpuBufferDesc bd{};
        std::uint64_t req_upload = 0;
        std::vector<SubresourceFootprintInfo> fps;
        std::vector<std::byte> payload;
        {
            std::lock_guard lock(s.mutex);
            auto it = s.assets.find(raw_id);
            if (it == s.assets.end() || it->second.state != StreamAssetState::UploadPending ||
                it->second.cancel_requested || it->second.upload_in_progress) {
                continue;
            }
            auto& rec = it->second;
            if (s.staging_bytes_in_use + rec.required_upload_bytes > s.config.max_staging_bytes) {
                ++s.staging_backpressure_events;
                continue;
            }
            // Reserve bounded staging budget up front and guard against concurrent cancel/evict
            rec.upload_in_progress = true;
            s.staging_bytes_in_use += rec.required_upload_bytes;
            if (s.staging_bytes_in_use > s.peak_staging_bytes) {
                s.peak_staging_bytes = s.staging_bytes_in_use;
            }
            rec.staging_bytes_reserved = rec.required_upload_bytes;
            is_texture = rec.is_texture;
            td = rec.tex_desc;
            td.debug_name = rec.debug_name;
            bd = rec.buf_desc;
            bd.debug_name = rec.debug_name;
            req_upload = rec.required_upload_bytes;
            fps = rec.footprints;
            payload = std::move(rec.cpu_payload);
        }

        auto slice_res = s.gpu_memory.allocate_upload_slice(req_upload, 512);
        if (!slice_res.has_value()) {
            // Transient upload ring backpressure: return payload & budget, retry next pump()!
            std::lock_guard lock(s.mutex);
            auto it = s.assets.find(raw_id);
            if (it != s.assets.end()) {
                it->second.upload_in_progress = false;
                if (s.staging_bytes_in_use >= it->second.staging_bytes_reserved) {
                    s.staging_bytes_in_use -= it->second.staging_bytes_reserved;
                } else {
                    s.staging_bytes_in_use = 0;
                }
                it->second.staging_bytes_reserved = 0;
                if (it->second.cancel_requested) {
                    it->second.state = StreamAssetState::FailedOrCanceled;
                    ++s.total_canceled;
                    s.record_terminal_unlocked(raw_id);
                } else {
                    it->second.cpu_payload = std::move(payload);
                }
            }
            ++s.staging_backpressure_events;
            continue;
        }

        core::Result<GpuResourceId> res_id = is_texture
                                                 ? s.gpu_memory.create_texture_2d(td)
                                                 : s.gpu_memory.create_buffer(bd);
        if (!res_id.has_value()) {
            s.gpu_memory.seal_upload_slice(slice_res->slice_token, {});
            std::lock_guard lock(s.mutex);
            auto it = s.assets.find(raw_id);
            if (it != s.assets.end()) {
                it->second.upload_in_progress = false;
                if (s.staging_bytes_in_use >= it->second.staging_bytes_reserved) {
                    s.staging_bytes_in_use -= it->second.staging_bytes_reserved;
                } else {
                    s.staging_bytes_in_use = 0;
                }
                it->second.staging_bytes_reserved = 0;
                it->second.state = StreamAssetState::FailedOrCanceled;
                it->second.last_error = res_id.error();
                ++s.total_failed;
                s.record_terminal_unlocked(raw_id);
            }
            continue;
        }

        ID3D12Resource* dst_res = s.gpu_memory.native_resource(*res_id);
        auto lease = s.command_pool.acquire_context(GpuQueueType::Copy, false);
        if (!lease.has_value() || dst_res == nullptr) {
            s.gpu_memory.seal_upload_slice(slice_res->slice_token, {});
            (void)s.gpu_memory.retire_resource(*res_id, {});
            std::lock_guard lock(s.mutex);
            auto it = s.assets.find(raw_id);
            if (it != s.assets.end()) {
                it->second.upload_in_progress = false;
                if (s.staging_bytes_in_use >= it->second.staging_bytes_reserved) {
                    s.staging_bytes_in_use -= it->second.staging_bytes_reserved;
                } else {
                    s.staging_bytes_in_use = 0;
                }
                it->second.staging_bytes_reserved = 0;
                it->second.state = StreamAssetState::FailedOrCanceled;
                it->second.last_error = !lease.has_value()
                                            ? lease.error()
                                            : core::Error::make(core::ErrorCategory::InvalidState,
                                                                "null D3D12 resource in AssetStreamer");
                ++s.total_failed;
                s.record_terminal_unlocked(raw_id);
            }
            continue;
        }

        if (is_texture) {
            const std::uint32_t bpp = bytes_per_pixel_for_format(td.dxgi_format);
            std::size_t src_cursor = 0;
            const std::uint32_t sub_count =
                static_cast<std::uint32_t>(td.mip_levels) * static_cast<std::uint32_t>(td.array_size);

            for (std::uint32_t sub = 0; sub < sub_count; ++sub) {
                const auto& fp = fps[sub];
                const std::size_t tight_row = static_cast<std::size_t>(fp.width) * bpp;
                for (std::uint32_t row = 0; row < fp.num_rows; ++row) {
                    const std::size_t dst_off =
                        static_cast<std::size_t>(fp.offset) +
                        static_cast<std::size_t>(row) * static_cast<std::size_t>(fp.row_pitch);
                    if (src_cursor + tight_row <= payload.size()) {
                        std::memcpy(
                            slice_res->mapped_cpu_ptr + dst_off,
                            payload.data() + src_cursor,
                            tight_row);
                    }
                    src_cursor += tight_row;
                }

                D3D12_TEXTURE_COPY_LOCATION dst_loc{};
                dst_loc.pResource = dst_res;
                dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                dst_loc.SubresourceIndex = sub;

                D3D12_TEXTURE_COPY_LOCATION src_loc{};
                src_loc.pResource = slice_res->upload_resource;
                src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                src_loc.PlacedFootprint.Offset = slice_res->offset + fp.offset;
                src_loc.PlacedFootprint.Footprint.Format = static_cast<DXGI_FORMAT>(td.dxgi_format);
                src_loc.PlacedFootprint.Footprint.Width = fp.width;
                src_loc.PlacedFootprint.Footprint.Height = fp.height;
                src_loc.PlacedFootprint.Footprint.Depth = 1;
                src_loc.PlacedFootprint.Footprint.RowPitch = fp.row_pitch;

                lease->recorder().copy_texture_region(dst_loc, 0, 0, 0, src_loc, nullptr);
            }
        } else {
            std::memcpy(
                slice_res->mapped_cpu_ptr,
                payload.data(),
                static_cast<std::size_t>(bd.size.value()));
            lease->recorder().copy_buffer_region(
                dst_res, 0, slice_res->upload_resource, slice_res->offset, bd.size.value());
        }

        auto tk = s.command_pool.submit_and_recycle(std::move(*lease), s.copy_queue);
        if (!tk.has_value()) {
            s.gpu_memory.seal_upload_slice(slice_res->slice_token, {});
            (void)s.gpu_memory.retire_resource(*res_id, {});
            std::lock_guard lock(s.mutex);
            auto it = s.assets.find(raw_id);
            if (it != s.assets.end()) {
                it->second.upload_in_progress = false;
                if (s.staging_bytes_in_use >= it->second.staging_bytes_reserved) {
                    s.staging_bytes_in_use -= it->second.staging_bytes_reserved;
                } else {
                    s.staging_bytes_in_use = 0;
                }
                it->second.staging_bytes_reserved = 0;
                it->second.state = StreamAssetState::FailedOrCanceled;
                it->second.last_error = tk.error();
                ++s.total_failed;
                s.record_terminal_unlocked(raw_id);
            }
            continue;
        }

        const memory::FenceDependency copy_dep{s.copy_queue.domain_id(), tk->epoch};
        s.gpu_memory.seal_upload_slice(
            slice_res->slice_token, std::span<const memory::FenceDependency>{&copy_dep, 1});
        // Explicit Copy -> Direct GPU-side visibility wait (zero CPU stall!)
        (void)s.direct_queue.insert_gpu_wait(s.copy_queue, tk->epoch);

        {
            std::lock_guard lock(s.mutex);
            auto it = s.assets.find(raw_id);
            if (it != s.assets.end()) {
                it->second.upload_in_progress = false;
                it->second.gpu_resource = *res_id;
                it->second.copy_fence_epoch = tk->epoch;
                it->second.state = StreamAssetState::GpuTransferSubmitted;
                s.total_bytes_uploaded += req_upload;
            }
        }
        ++uploads_dispatched;
    }

    (void)s.retirement.poll();
    return {};
}

GpuDescriptorTableHandle AssetStreamer::get_descriptor_or_fallback(
    StreamAssetId id) const noexcept {
    if (!impl_ || !impl_->st) {
        return GpuDescriptorTableHandle{};
    }
    const auto& s = *impl_->st;
    std::lock_guard lock(s.mutex);
    auto it = s.assets.find(id.value());
    if (it != s.assets.end() &&
        it->second.state == StreamAssetState::DescriptorPublished &&
        it->second.gpu_srv.is_valid()) {
        return it->second.gpu_srv;
    }
    return s.fallback_gpu_srv;
}

CpuDescriptorHandle AssetStreamer::get_cpu_descriptor_or_fallback(
    StreamAssetId id) const noexcept {
    if (!impl_ || !impl_->st) {
        return CpuDescriptorHandle{};
    }
    const auto& s = *impl_->st;
    std::lock_guard lock(s.mutex);
    auto it = s.assets.find(id.value());
    if (it != s.assets.end() &&
        it->second.state == StreamAssetState::DescriptorPublished &&
        it->second.cpu_srv.is_valid()) {
        return it->second.cpu_srv;
    }
    return s.fallback_cpu_srv;
}

GpuDescriptorTableHandle AssetStreamer::fallback_gpu_descriptor() const noexcept {
    if (!impl_ || !impl_->st) {
        return GpuDescriptorTableHandle{};
    }
    std::lock_guard lock(impl_->st->mutex);
    return impl_->st->fallback_gpu_srv;
}

CpuDescriptorHandle AssetStreamer::fallback_cpu_descriptor() const noexcept {
    if (!impl_ || !impl_->st) {
        return CpuDescriptorHandle{};
    }
    std::lock_guard lock(impl_->st->mutex);
    return impl_->st->fallback_cpu_srv;
}

GpuResourceId AssetStreamer::fallback_resource_id() const noexcept {
    if (!impl_ || !impl_->st) {
        return GpuResourceId{};
    }
    std::lock_guard lock(impl_->st->mutex);
    return impl_->st->fallback_resource;
}

core::Result<StreamAssetStatus> AssetStreamer::query_status(
    StreamAssetId id) const noexcept {
    if (!impl_ || !impl_->st) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "AssetStreamer is shut down"));
    }
    const auto& s = *impl_->st;
    std::lock_guard lock(s.mutex);
    auto it = s.assets.find(id.value());
    if (it == s.assets.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "StreamAssetId not found"));
    }
    const auto& rec = it->second;
    StreamAssetStatus out{};
    out.id = rec.id;
    out.state = rec.state;
    out.gpu_resource = rec.gpu_resource;
    out.cpu_srv = rec.cpu_srv;
    out.gpu_srv = (rec.state == StreamAssetState::DescriptorPublished)
                      ? rec.gpu_srv
                      : GpuDescriptorTableHandle{};
    out.copy_fence_epoch = rec.copy_fence_epoch;
    out.staging_bytes_reserved = rec.staging_bytes_reserved;
    out.width = rec.tex_desc.width;
    out.height = rec.tex_desc.height;
    out.mip_levels = rec.tex_desc.mip_levels;
    out.array_size = rec.tex_desc.array_size;
    out.is_texture = rec.is_texture;
    out.last_error = rec.last_error;
    return out;
}

AssetStreamerMetrics AssetStreamer::metrics() const noexcept {
    AssetStreamerMetrics m{};
    if (!impl_ || !impl_->st) {
        return m;
    }
    const auto& s = *impl_->st;
    std::lock_guard lock(s.mutex);
    for (const auto& [k, rec] : s.assets) {
        if (rec.state != StreamAssetState::Reclaimed &&
            rec.state != StreamAssetState::FailedOrCanceled) {
            ++m.active_assets;
        }
        if (rec.state == StreamAssetState::DescriptorPublished) {
            ++m.published_assets;
        }
        if (rec.state == StreamAssetState::UploadPending) {
            ++m.pending_upload_assets;
        }
    }
    m.in_flight_io_reads = s.in_flight_io_reads;
    m.total_requested = s.total_requested;
    m.total_published = s.total_published;
    m.total_canceled = s.total_canceled;
    m.total_evicted = s.total_evicted;
    m.total_reclaimed = s.total_reclaimed;
    m.total_failed = s.total_failed;
    m.staging_bytes_in_use = s.staging_bytes_in_use;
    m.peak_staging_bytes = s.peak_staging_bytes;
    m.staging_budget_bytes = s.config.max_staging_bytes;
    m.staging_backpressure_events = s.staging_backpressure_events;
    m.total_bytes_uploaded = s.total_bytes_uploaded;
    m.contention = s.mutex.snapshot();
    return m;
}

core::Status AssetStreamer::shutdown() noexcept {
    if (!impl_ || !impl_->st) {
        return {};
    }
    auto& s = *impl_->st;

    std::vector<kernel::IoRequestId> io_to_cancel;
    {
        std::lock_guard lock(s.mutex);
        if (s.shut_down) {
            return {};
        }
        s.shut_down = true;
        for (auto& [k, rec] : s.assets) {
            rec.cancel_requested = true;
            if (rec.state == StreamAssetState::Reading && rec.io_req_id.is_valid()) {
                io_to_cancel.push_back(rec.io_req_id);
            }
        }
    }

    // Cancel & drain in-flight AsyncIoEngine reads strictly outside locks!
    if (s.async_io != nullptr && !io_to_cancel.empty()) {
        for (const auto req_id : io_to_cancel) {
            (void)s.async_io->cancel_request(req_id);
        }
        (void)s.async_io->drain_all(core::Duration{5'000'000'000ULL});
        for (const auto req_id : io_to_cancel) {
            (void)s.async_io->acknowledge_and_reclaim(req_id);
        }
    }

    // Drain Copy and Direct GPU queues outside locks before retiring all resources!
    (void)s.copy_queue.wait_for_idle_cpu();
    (void)s.direct_queue.wait_for_idle_cpu();

    std::vector<GpuResourceId> resources_to_retire;
    std::vector<GpuDescriptorTableHandle> gpu_descs_to_retire;
    std::vector<CpuDescriptorHandle> cpu_descs_to_free;
    struct VaCleanup {
        memory::VaHandle va_h{};
        memory::PhysicalAllocationId backing{};
        std::uint64_t mapped_size{0};
    };
    std::vector<VaCleanup> va_cleanups;

    {
        std::lock_guard lock(s.mutex);
        for (auto& [k, rec] : s.assets) {
            if (rec.io_va_handle.is_valid() || rec.io_backing.is_valid()) {
                va_cleanups.push_back(VaCleanup{rec.io_va_handle, rec.io_backing, rec.io_mapped_size});
            }
            if (rec.gpu_resource.is_valid()) {
                resources_to_retire.push_back(rec.gpu_resource);
            }
            if (rec.gpu_srv.is_valid()) {
                gpu_descs_to_retire.push_back(rec.gpu_srv);
            }
            if (rec.cpu_srv.is_valid()) {
                cpu_descs_to_free.push_back(rec.cpu_srv);
            }
        }
        s.assets.clear();
        s.terminal_history.clear();
        s.staging_bytes_in_use = 0;
        s.in_flight_io_reads = 0;

        if (s.fallback_resource.is_valid()) {
            resources_to_retire.push_back(s.fallback_resource);
            s.fallback_resource = GpuResourceId{};
        }
        if (s.fallback_gpu_srv.is_valid()) {
            gpu_descs_to_retire.push_back(s.fallback_gpu_srv);
            s.fallback_gpu_srv = GpuDescriptorTableHandle{};
        }
        if (s.fallback_cpu_srv.is_valid()) {
            cpu_descs_to_free.push_back(s.fallback_cpu_srv);
            s.fallback_cpu_srv = CpuDescriptorHandle{};
        }
    }

    for (const auto& vc : va_cleanups) {
        s.release_io_va_buffer(vc.va_h, vc.backing, vc.mapped_size);
    }
    for (const auto& r : resources_to_retire) {
        (void)s.gpu_memory.retire_resource(r, {});
    }
    for (const auto& g : gpu_descs_to_retire) {
        (void)s.descriptors.retire_persistent_gpu_range(DescriptorHeapKind::CbvSrvUav, g, {});
    }
    for (const auto& c : cpu_descs_to_free) {
        (void)s.descriptors.free_cpu_descriptor(c);
    }

    (void)s.retirement.poll();
    s.descriptors.reclaim_completed();
    s.gpu_memory.reclaim_completed_uploads();
    return {};
}

}  // namespace pz::graphics
