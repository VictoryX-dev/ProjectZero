// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/graphics/dxil_ingestion.hpp"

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
#include <unknwn.h>
#include <oleauto.h>
#include <d3d12shader.h>
#include <dxcapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <fstream>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "pz/core/compatibility_diagnostics.hpp"
#include "pz/core/time.hpp"

namespace pz::graphics {

namespace {

using Microsoft::WRL::ComPtr;

// Exact SFI0 feature bitmasks from Windows SDK <d3d12shader.h>
constexpr std::uint64_t kSfiNative16BitOps = D3D_SHADER_REQUIRES_NATIVE_16BIT_OPS;
constexpr std::uint64_t kSfiWaveOps = D3D_SHADER_REQUIRES_WAVE_OPS;
constexpr std::uint64_t kSfiResourceDescriptorHeapIndexing = D3D_SHADER_REQUIRES_RESOURCE_DESCRIPTOR_HEAP_INDEXING;
constexpr std::uint64_t kSfiSamplerDescriptorHeapIndexing = D3D_SHADER_REQUIRES_SAMPLER_DESCRIPTOR_HEAP_INDEXING;

[[nodiscard]] constexpr std::uint32_t make_fourcc(char a, char b, char c, char d) noexcept {
    return static_cast<std::uint32_t>(static_cast<std::uint8_t>(a)) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(b)) << 8u) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(c)) << 16u) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(d)) << 24u);
}

[[nodiscard]] std::uint32_t read_u32_le(std::span<const std::byte> data, std::size_t off) noexcept {
    std::uint32_t v = 0;
    std::memcpy(&v, data.data() + off, sizeof(v));
    return v;
}

[[nodiscard]] std::uint64_t read_u64_le(std::span<const std::byte> data, std::size_t off) noexcept {
    std::uint64_t v = 0;
    std::memcpy(&v, data.data() + off, sizeof(v));
    return v;
}

struct Hash128Key {
    std::uint64_t lo{0};
    std::uint64_t hi{0};
    [[nodiscard]] constexpr bool operator==(const Hash128Key&) const noexcept = default;
};

struct Hash128KeyHash {
    [[nodiscard]] std::size_t operator()(const Hash128Key& k) const noexcept {
        return static_cast<std::size_t>(k.lo ^ (k.hi * 0x9E37'79B9'7F4A'7C15ULL));
    }
};

[[nodiscard]] Hash128Key compute_dxil_hash128(std::span<const std::byte> bytes) noexcept {
    std::uint64_t lo = 14695981039346656037ULL;
    std::uint64_t hi = 0x9E37'79B9'7F4A'7C15ULL;
    for (const std::byte b : bytes) {
        const auto u = static_cast<std::uint64_t>(b);
        lo ^= u;
        lo *= 1099511628211ULL;
        hi ^= u + 0x9E37'79B9'7F4A'7C15ULL + (hi << 6u) + (hi >> 2u);
        hi *= 0xBF58'476D'1CE4'E5B9ULL;
    }
    if (lo == 0 && hi == 0) {
        lo = 1ULL;
    }
    return Hash128Key{lo, hi};
}

// =============================================================================
// In-Process Windows SDK dxil.dll (IDxcValidator) + dxcompiler.dll (Utils/Refl)
// =============================================================================

struct DxilSdkRuntime {
    std::mutex init_mutex{};
    bool attempted{false};
    HMODULE dxil_module{nullptr};
    HMODULE dxcompiler_module{nullptr};
    DxcCreateInstanceProc dxil_create_instance{nullptr};
    DxcCreateInstanceProc compiler_create_instance{nullptr};

    static DxilSdkRuntime& instance() noexcept {
        static DxilSdkRuntime rt;
        return rt;
    }

    bool ensure_loaded() noexcept {
        std::lock_guard lock(init_mutex);
        if (attempted) {
            return dxil_create_instance != nullptr && compiler_create_instance != nullptr;
        }
        attempted = true;

        static constexpr const wchar_t* kSearchDirs[] = {
            nullptr,
            L"C:\\Program Files (x86)\\Windows Kits\\10\\bin\\10.0.22621.0\\x64\\",
            L"C:\\Program Files (x86)\\Windows Kits\\10\\bin\\10.0.26100.0\\x64\\",
            L"C:\\Program Files (x86)\\Windows Kits\\10\\bin\\10.0.20348.0\\x64\\",
            L"C:\\Program Files (x86)\\Windows Kits\\10\\bin\\10.0.19041.0\\x64\\",
        };

        for (const wchar_t* dir : kSearchDirs) {
            std::wstring dxil_path = dir ? (std::wstring(dir) + L"dxil.dll") : L"dxil.dll";
            std::wstring comp_path = dir ? (std::wstring(dir) + L"dxcompiler.dll") : L"dxcompiler.dll";

            const DWORD flags = dir ? (LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS) : 0u;
            HMODULE hm_dxil = LoadLibraryExW(dxil_path.c_str(), nullptr, flags);
            if (!hm_dxil) {
                continue;
            }
            auto fn_dxil = reinterpret_cast<DxcCreateInstanceProc>(
                GetProcAddress(hm_dxil, "DxcCreateInstance"));
            if (!fn_dxil) {
                FreeLibrary(hm_dxil);
                continue;
            }

            HMODULE hm_comp = LoadLibraryExW(comp_path.c_str(), nullptr, flags);
            if (!hm_comp) {
                FreeLibrary(hm_dxil);
                continue;
            }
            auto fn_comp = reinterpret_cast<DxcCreateInstanceProc>(
                GetProcAddress(hm_comp, "DxcCreateInstance"));
            if (!fn_comp) {
                FreeLibrary(hm_comp);
                FreeLibrary(hm_dxil);
                continue;
            }

            dxil_module = hm_dxil;
            dxcompiler_module = hm_comp;
            dxil_create_instance = fn_dxil;
            compiler_create_instance = fn_comp;
            return true;
        }
        return false;
    }
};

struct DxbcPartView {
    std::uint32_t fourcc{0};
    std::span<const std::byte> payload{};
};

struct ParsedDxbcContainer {
    bool has_non_zero_hash{false};
    std::vector<DxbcPartView> parts{};

    [[nodiscard]] const DxbcPartView* find_part(std::uint32_t fourcc) const noexcept {
        for (const auto& p : parts) {
            if (p.fourcc == fourcc) {
                return &p;
            }
        }
        return nullptr;
    }
};

[[nodiscard]] core::Result<ParsedDxbcContainer> parse_dxbc_container(
    std::span<const std::byte> bytes) noexcept {
    if (bytes.size() < 32u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "DXIL container truncated (< 32-byte DXBC header)"));
    }
    if (bytes[0] != std::byte{'D'} || bytes[1] != std::byte{'X'} ||
        bytes[2] != std::byte{'B'} || bytes[3] != std::byte{'C'}) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "DXIL container missing DXBC magic header"));
    }

    const std::uint32_t total_size = read_u32_le(bytes, 24u);
    const std::uint32_t part_count = read_u32_le(bytes, 28u);
    if (total_size != bytes.size() || part_count == 0u || part_count > 128u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "DXIL container has invalid total_size or part_count"));
    }
    const std::size_t offsets_end = 32u + static_cast<std::size_t>(part_count) * 4u;
    if (offsets_end > bytes.size()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "DXIL container part offset table exceeds buffer size"));
    }

    ParsedDxbcContainer out{};
    for (std::size_t i = 4u; i < 20u; ++i) {
        if (bytes[i] != std::byte{0}) {
            out.has_non_zero_hash = true;
            break;
        }
    }

    try {
        out.parts.reserve(part_count);
        for (std::uint32_t i = 0; i < part_count; ++i) {
            const std::uint32_t part_off = read_u32_le(bytes, 32u + static_cast<std::size_t>(i) * 4u);
            if (static_cast<std::size_t>(part_off) + 8u > bytes.size()) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument,
                    "DXIL part header out of bounds"));
            }
            const std::uint32_t fourcc = read_u32_le(bytes, part_off);
            const std::uint32_t part_sz = read_u32_le(bytes, static_cast<std::size_t>(part_off) + 4u);
            if (static_cast<std::size_t>(part_off) + 8u + static_cast<std::size_t>(part_sz) > bytes.size()) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument,
                    "DXIL part payload out of bounds"));
            }
            out.parts.push_back(DxbcPartView{
                .fourcc = fourcc,
                .payload = bytes.subspan(static_cast<std::size_t>(part_off) + 8u, part_sz),
            });
        }
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "failed to allocate DXBC part table"));
    }
    return out;
}

void parse_sig1_chunk(
    std::span<const std::byte> payload,
    std::vector<DxilSignatureElement>& out_elements) noexcept {
    if (payload.size() < 8u) {
        return;
    }
    const std::uint32_t count = read_u32_le(payload, 0u);
    const std::uint32_t offset = read_u32_le(payload, 4u);
    if (count == 0u || count > 64u) {
        return;
    }
    constexpr std::size_t kElemSize = 32u;
    if (static_cast<std::size_t>(offset) + static_cast<std::size_t>(count) * kElemSize > payload.size()) {
        return;
    }
    try {
        out_elements.clear();
        out_elements.reserve(count);
        for (std::uint32_t i = 0; i < count; ++i) {
            const std::size_t base = static_cast<std::size_t>(offset) + static_cast<std::size_t>(i) * kElemSize;
            const std::uint32_t name_off = read_u32_le(payload, base + 4u);
            const std::uint32_t sem_idx = read_u32_le(payload, base + 8u);
            const std::uint32_t sys_val = read_u32_le(payload, base + 12u);
            const std::uint32_t comp_type = read_u32_le(payload, base + 16u);
            const auto mask = static_cast<std::uint8_t>(payload[base + 24u]);

            std::string name;
            if (name_off < payload.size()) {
                std::size_t end = name_off;
                while (end < payload.size() && end - name_off < 128u && payload[end] != std::byte{0}) {
                    ++end;
                }
                name.assign(
                    reinterpret_cast<const char*>(payload.data() + name_off),
                    end - name_off);
            }
            out_elements.push_back(DxilSignatureElement{
                .semantic_name = std::move(name),
                .semantic_index = sem_idx,
                .component_type = comp_type,
                .mask = mask,
                .system_value_type = sys_val,
            });
        }
    } catch (...) {
    }
}

[[nodiscard]] bool iequals_ascii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool map_psv_resource_type(
    std::uint32_t res_type,
    std::uint32_t res_kind,
    IrResourceKind& out_kind) noexcept {
    // DirectXShaderCompiler DxilPipelineStateValidation.h PSVResourceType enum:
    // 1=Sampler, 2=CBV, 3=SRVTyped, 4=SRVRaw, 5=SRVStructured,
    // 6=UAVTyped, 7=UAVRaw, 8=UAVStructured, 9=SRVStructuredWithCounter, 10=UAVStructuredWithCounter
    // PSVResourceKind: 6=Texture2DArray
    switch (res_type) {
        case 1u: out_kind = IrResourceKind::Sampler; return true;
        case 2u: out_kind = IrResourceKind::ConstantBuffer; return true;
        case 3u:
            out_kind = (res_kind == 6u) ? IrResourceKind::Texture2DArray : IrResourceKind::Texture2D;
            return true;
        case 4u: out_kind = IrResourceKind::ByteAddressBuffer; return true;
        case 5u:
        case 9u: out_kind = IrResourceKind::StructuredBuffer; return true;
        case 6u: out_kind = IrResourceKind::RWTexture2D; return true;
        case 7u: out_kind = IrResourceKind::RWByteAddressBuffer; return true;
        case 8u:
        case 10u: out_kind = IrResourceKind::RWStructuredBuffer; return true;
        default: return false;
    }
}

void parse_psv0_chunk(
    std::span<const std::byte> payload,
    DxilShaderMetadata& meta) noexcept {
    if (payload.size() < 4u) {
        return;
    }
    const std::uint32_t info_size = read_u32_le(payload, 0u);
    if (info_size < 24u || static_cast<std::size_t>(info_size) + 4u > payload.size()) {
        return;
    }

    const std::size_t info_base = 4u;
    meta.min_expected_wave_lane_count = read_u32_le(payload, info_base + 16u);

    // PSVRuntimeInfo2 (>= 48 bytes) carries Compute NumThreadsX/Y/Z at offsets +36, +40, +44.
    if (meta.stage == GuestShaderStage::Compute && info_size >= 48u) {
        const std::uint32_t tx = read_u32_le(payload, info_base + 36u);
        const std::uint32_t ty = read_u32_le(payload, info_base + 40u);
        const std::uint32_t tz = read_u32_le(payload, info_base + 44u);
        if (tx > 0u && ty > 0u && tz > 0u) {
            meta.compute_threads = {tx, ty, tz};
        }
    }

    std::size_t cursor = info_base + static_cast<std::size_t>(info_size);
    if (cursor + 4u > payload.size()) {
        return;
    }
    const std::uint32_t res_count = read_u32_le(payload, cursor);
    cursor += 4u;
    if (res_count == 0u || res_count > 1024u) {
        return;
    }
    if (cursor + 4u > payload.size()) {
        return;
    }
    const std::uint32_t res_info_size = read_u32_le(payload, cursor);
    cursor += 4u;
    // PSVResourceBindInfo0 is 16 bytes; PSVResourceBindInfo1 is 24 bytes.
    if (res_info_size < 16u || res_info_size > 256u) {
        return;
    }
    const std::uint64_t total_res_bytes =
        static_cast<std::uint64_t>(res_count) * static_cast<std::uint64_t>(res_info_size);
    if (total_res_bytes > payload.size() - cursor) {
        return;
    }

    try {
        if (meta.bound_resources.empty()) {
            meta.bound_resources.reserve(res_count);
            for (std::uint32_t i = 0; i < res_count; ++i) {
                const std::size_t off = cursor + static_cast<std::size_t>(i) * res_info_size;
                const std::uint32_t res_type = read_u32_le(payload, off + 0u);
                const std::uint32_t space = read_u32_le(payload, off + 4u);
                const std::uint32_t lower_bound = read_u32_le(payload, off + 8u);
                const std::uint32_t upper_bound = read_u32_le(payload, off + 12u);
                const std::uint32_t res_kind = (res_info_size >= 24u) ? read_u32_le(payload, off + 16u) : 0u;

                IrResourceKind mapped_kind = IrResourceKind::ConstantBuffer;
                if (!map_psv_resource_type(res_type, res_kind, mapped_kind)) {
                    continue;
                }
                const bool unbounded = (upper_bound == 0xFFFFFFFFu);
                const std::uint32_t bind_count =
                    unbounded ? 0u : ((upper_bound >= lower_bound) ? (upper_bound - lower_bound + 1u) : 1u);

                meta.bound_resources.push_back(DxilBoundResource{
                    .kind = mapped_kind,
                    .shader_register = lower_bound,
                    .register_space = space,
                    .bind_count = bind_count,
                    .unbounded = unbounded,
                    .name = {},
                });
            }
        }
    } catch (...) {
    }
}

void summarize_ps_outputs(DxilShaderMetadata& meta) noexcept {
    if (meta.stage != GuestShaderStage::Pixel) {
        return;
    }
    meta.rtv_output_mask = 0u;
    meta.writes_depth = false;
    for (const auto& el : meta.output_signature) {
        if (iequals_ascii(el.semantic_name, "SV_Target") || iequals_ascii(el.semantic_name, "SV_TARGET")) {
            if (el.semantic_index < 8u) {
                meta.rtv_output_mask |= static_cast<std::uint8_t>(1u << el.semantic_index);
            }
        } else if (iequals_ascii(el.semantic_name, "SV_Depth") ||
                   iequals_ascii(el.semantic_name, "SV_DepthGreaterEqual") ||
                   iequals_ascii(el.semantic_name, "SV_DepthLessEqual")) {
            meta.writes_depth = true;
        }
    }
}

[[nodiscard]] IrResourceKind map_d3d_input_type(const D3D12_SHADER_INPUT_BIND_DESC& d) noexcept {
    switch (d.Type) {
        case D3D_SIT_CBUFFER:
        case D3D_SIT_TBUFFER:
            return IrResourceKind::ConstantBuffer;
        case D3D_SIT_SAMPLER:
            return IrResourceKind::Sampler;
        case D3D_SIT_TEXTURE:
            if (d.Dimension == D3D_SRV_DIMENSION_TEXTURE2DARRAY) {
                return IrResourceKind::Texture2DArray;
            }
            return IrResourceKind::Texture2D;
        case D3D_SIT_STRUCTURED:
            return IrResourceKind::StructuredBuffer;
        case D3D_SIT_BYTEADDRESS:
            return IrResourceKind::ByteAddressBuffer;
        case D3D_SIT_UAV_RWTYPED:
            return IrResourceKind::RWTexture2D;
        case D3D_SIT_UAV_RWSTRUCTURED:
        case D3D_SIT_UAV_APPEND_STRUCTURED:
        case D3D_SIT_UAV_CONSUME_STRUCTURED:
        case D3D_SIT_UAV_RWSTRUCTURED_WITH_COUNTER:
            return IrResourceKind::RWStructuredBuffer;
        case D3D_SIT_UAV_RWBYTEADDRESS:
            return IrResourceKind::RWByteAddressBuffer;
        default:
            return IrResourceKind::Texture2D;
    }
}

[[nodiscard]] std::uint32_t dxgi_format_for_sig_element(const DxilSignatureElement& el) noexcept {
    const std::uint8_t m = el.mask & 0x0Fu;
    int comps = 0;
    for (int bit = 0; bit < 4; ++bit) {
        if ((m & (1u << bit)) != 0u) {
            ++comps;
        }
    }
    if (el.component_type == D3D_REGISTER_COMPONENT_UINT32) {
        if (comps <= 1) return 42u;  // R32_UINT
        if (comps == 2) return 17u;  // R32G32_UINT
        if (comps == 3) return 7u;   // R32G32B32_UINT
        return 3u;                   // R32G32B32A32_UINT
    }
    if (el.component_type == D3D_REGISTER_COMPONENT_SINT32) {
        if (comps <= 1) return 43u;  // R32_SINT
        if (comps == 2) return 18u;  // R32G32_SINT
        if (comps == 3) return 8u;   // R32G32B32_SINT
        return 4u;                   // R32G32B32A32_SINT
    }
    if (comps <= 1) return 41u;      // R32_FLOAT
    if (comps == 2) return 16u;      // R32G32_FLOAT
    if (comps == 3) return 6u;       // R32G32B32_FLOAT
    return 2u;                       // R32G32B32A32_FLOAT
}

[[nodiscard]] bool is_sv_semantic(std::string_view name) noexcept {
    return name.size() >= 3u &&
           (name[0] == 'S' || name[0] == 's') &&
           (name[1] == 'V' || name[1] == 'v') &&
           name[2] == '_';
}

}  // namespace

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

struct ExternalDxilIngestor::Impl {
    bool validator_loaded{false};
    bool allow_m10_raytracing_and_mesh{false};
    std::uint32_t max_device_sm_major{6u};
    std::uint32_t max_device_sm_minor{7u};

    // Lock Level 0.46 (never held across IDxcValidator::Validate or COM reflection).
    mutable memory::ContentionSharedMutex cache_mutex{};
    std::unordered_map<Hash128Key, IngestedDxilArtifact, Hash128KeyHash> cache{};

    std::atomic<std::uint64_t> cache_hits{0};
    std::atomic<std::uint64_t> cache_misses{0};
    std::atomic<std::uint64_t> validations_succeeded{0};
    std::atomic<std::uint64_t> validations_failed{0};
    std::atomic<std::uint64_t> unsupported_stage_rejections{0};
    std::atomic<std::uint64_t> stripped_reflection_ingested{0};
    std::atomic<std::uint64_t> total_validation_time_ns{0};
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

void ExternalDxilIngestor::ImplDeleter::operator()(Impl* p) const noexcept {
    delete p;
}

ExternalDxilIngestor::ExternalDxilIngestor(std::unique_ptr<Impl, ImplDeleter> impl) noexcept
    : impl_(std::move(impl)) {}

ExternalDxilIngestor::~ExternalDxilIngestor() noexcept = default;

core::Result<std::unique_ptr<ExternalDxilIngestor>> ExternalDxilIngestor::create(
    const D3d12DeviceContext* device) noexcept {
    return create_with_options(device, DxilIngestorOptions{});
}

core::Result<std::unique_ptr<ExternalDxilIngestor>> ExternalDxilIngestor::create_with_options(
    const D3d12DeviceContext* device,
    const DxilIngestorOptions& options) noexcept {
    std::unique_ptr<Impl, ImplDeleter> impl(new (std::nothrow) Impl());
    if (!impl) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "failed to allocate ExternalDxilIngestor::Impl"));
    }

    impl->allow_m10_raytracing_and_mesh = options.allow_m10_raytracing_and_mesh;
    impl->validator_loaded = DxilSdkRuntime::instance().ensure_loaded();
    if (!impl->validator_loaded) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::UnsupportedFeature,
            "Windows SDK dxil.dll / dxcompiler.dll unavailable for in-process IDxcValidator"));
    }

    if (device != nullptr && device->native_device() != nullptr) {
        const std::uint32_t sm = device->capabilities().max_shader_model;
        if (sm >= 0x60u) {
            impl->max_device_sm_major = (sm >> 4u) & 0xFu;
            impl->max_device_sm_minor = sm & 0xFu;
        }
    }

    try {
        return std::unique_ptr<ExternalDxilIngestor>(new ExternalDxilIngestor(std::move(impl)));
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "failed to allocate ExternalDxilIngestor"));
    }
}

core::Result<IngestedDxilArtifact> ExternalDxilIngestor::ingest_dxil_bytes(
    std::span<const std::byte> dxil_bytes,
    std::string_view debug_label) noexcept {
    if (!impl_ || !impl_->validator_loaded) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "ExternalDxilIngestor is not initialized"));
    }
    if (dxil_bytes.empty()) {
        impl_->validations_failed.fetch_add(1, std::memory_order_relaxed);
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "cannot ingest empty DXIL byte span"));
    }

    const Hash128Key key = compute_dxil_hash128(dxil_bytes);
    {
        std::shared_lock lock(impl_->cache_mutex);
        if (const auto it = impl_->cache.find(key); it != impl_->cache.end()) {
            impl_->cache_hits.fetch_add(1, std::memory_order_relaxed);
            try {
                IngestedDxilArtifact copy = it->second;
                copy.cache_hit = true;
                return copy;
            } catch (...) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::OutOfMemory,
                    "failed to copy cached IngestedDxilArtifact"));
            }
        }
    }

    impl_->cache_misses.fetch_add(1, std::memory_order_relaxed);
    const auto t0 = core::MonotonicClock::now();

    // Step 1: Bounds-checked DXBC container parse (strictly outside cache_mutex).
    auto container_r = parse_dxbc_container(dxil_bytes);
    if (!container_r.has_value()) {
        impl_->validations_failed.fetch_add(1, std::memory_order_relaxed);
        return std::unexpected(container_r.error());
    }
    const auto& container = *container_r;
    if (!container.has_non_zero_hash) {
        impl_->validations_failed.fetch_add(1, std::memory_order_relaxed);
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "external DXIL container is unsigned (zero DXBC hash digest)"));
    }

    const DxbcPartView* dxil_part = container.find_part(make_fourcc('D', 'X', 'I', 'L'));
    if (dxil_part == nullptr || dxil_part->payload.size() < 24u) {
        impl_->validations_failed.fetch_add(1, std::memory_order_relaxed);
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "DXBC container does not contain a valid DXIL program chunk"));
    }

    // Step 2: Parse DXIL Program Header -> stage & Shader Model (deterministically reject unsupported stages).
    const std::uint32_t prog_ver = read_u32_le(dxil_part->payload, 0u);
    const std::uint32_t prog_type = (prog_ver >> 16u) & 0xFFFFu;
    const std::uint32_t sm_major = (prog_ver >> 4u) & 0xFu;
    const std::uint32_t sm_minor = prog_ver & 0xFu;

    DxilShaderMetadata meta{};
    meta.shader_model_major = sm_major;
    meta.shader_model_minor = sm_minor;
    meta.dxil_hash_lo = key.lo;
    meta.dxil_hash_hi = key.hi;

    auto reject_stage = [&](std::string_view reason) -> core::Result<IngestedDxilArtifact> {
        impl_->unsupported_stage_rejections.fetch_add(1, std::memory_order_relaxed);
        impl_->validations_failed.fetch_add(1, std::memory_order_relaxed);
        core::CompatibilityDiagnostics::instance().record(
            core::DiagnosticCategory::UnsupportedShaderConstruct,
            core::ErrorCategory::UnsupportedFeature,
            "pz_graphics::ExternalDxilIngestor",
            reason,
            prog_ver);
        return std::unexpected(core::Error::make(core::ErrorCategory::UnsupportedFeature, reason));
    };

    switch (prog_type) {
        case 0u: meta.stage = GuestShaderStage::Pixel; break;
        case 1u: meta.stage = GuestShaderStage::Vertex; break;
        case 5u: meta.stage = GuestShaderStage::Compute; break;
        case 2u: return reject_stage("external DXIL Geometry shader stage is unsupported in M9 (ADR-043)");
        case 3u: return reject_stage("external DXIL Hull shader stage is unsupported in M9 (ADR-043)");
        case 4u: return reject_stage("external DXIL Domain shader stage is unsupported in M9 (ADR-043)");
        case 6u:
            if (impl_->allow_m10_raytracing_and_mesh) {
                meta.stage = GuestShaderStage::Raytracing;
                break;
            }
            return reject_stage("external DXIL Raytracing Library/stage is deferred to Milestone 10 (ADR-027/043)");
        case 7u:
        case 8u:
        case 9u:
        case 10u:
        case 11u:
        case 12u:
            return reject_stage("external DXIL Raytracing standalone stage requires lib_6_x container (ADR-049)");
        case 13u:
            if (impl_->allow_m10_raytracing_and_mesh) {
                meta.stage = GuestShaderStage::Mesh;
                break;
            }
            return reject_stage("external DXIL Mesh shader stage is deferred to Milestone 10 (ADR-027/043)");
        case 14u:
            if (impl_->allow_m10_raytracing_and_mesh) {
                meta.stage = GuestShaderStage::Amplification;
                break;
            }
            return reject_stage("external DXIL Amplification shader stage is deferred to Milestone 10 (ADR-027/043)");
        default:
            return reject_stage("external DXIL has unknown or unsupported shader stage type (ADR-043)");
    }

    if (sm_major != 6u || sm_minor > 7u ||
        sm_major > impl_->max_device_sm_major ||
        (sm_major == impl_->max_device_sm_major && sm_minor > impl_->max_device_sm_minor)) {
        return reject_stage("external DXIL Shader Model exceeds supported host SM 6.0..6.7 capability (ADR-043)");
    }

    // Step 3: Cryptographic & structural validation via Windows SDK dxil.dll IDxcValidator::Validate!
    auto& sdk = DxilSdkRuntime::instance();
    if (!sdk.ensure_loaded() || sdk.dxil_create_instance == nullptr || sdk.compiler_create_instance == nullptr) {
        impl_->validations_failed.fetch_add(1, std::memory_order_relaxed);
        return std::unexpected(core::Error::make(
            core::ErrorCategory::UnsupportedFeature,
            "dxil.dll IDxcValidator runtime unavailable"));
    }

    try {
        ComPtr<IDxcUtils> utils;
        HRESULT hr = sdk.compiler_create_instance(CLSID_DxcUtils, IID_PPV_ARGS(&utils));
        if (FAILED(hr) || !utils) {
            impl_->validations_failed.fetch_add(1, std::memory_order_relaxed);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "DxcCreateInstance(CLSID_DxcUtils) failed",
                static_cast<std::uint32_t>(hr)));
        }

        ComPtr<IDxcBlobEncoding> pinned_blob;
        hr = utils->CreateBlobFromPinned(
            dxil_bytes.data(),
            static_cast<UINT32>(dxil_bytes.size()),
            DXC_CP_ACP,
            &pinned_blob);
        if (FAILED(hr) || !pinned_blob) {
            impl_->validations_failed.fetch_add(1, std::memory_order_relaxed);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "IDxcUtils::CreateBlobFromPinned failed",
                static_cast<std::uint32_t>(hr)));
        }

        ComPtr<IDxcValidator> validator;
        hr = sdk.dxil_create_instance(CLSID_DxcValidator, IID_PPV_ARGS(&validator));
        if (FAILED(hr) || !validator) {
            impl_->validations_failed.fetch_add(1, std::memory_order_relaxed);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "DxcCreateInstance(CLSID_DxcValidator) from dxil.dll failed",
                static_cast<std::uint32_t>(hr)));
        }

        ComPtr<IDxcOperationResult> val_result;
        hr = validator->Validate(pinned_blob.Get(), DxcValidatorFlags_Default, &val_result);
        if (FAILED(hr) || !val_result) {
            impl_->validations_failed.fetch_add(1, std::memory_order_relaxed);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "IDxcValidator::Validate invocation failed",
                static_cast<std::uint32_t>(hr)));
        }

        HRESULT val_status = E_FAIL;
        (void)val_result->GetStatus(&val_status);
        if (FAILED(val_status)) {
            std::string diag_detail = "external DXIL failed IDxcValidator validation";
            if (!debug_label.empty()) {
                diag_detail.append(" [");
                diag_detail.append(debug_label);
                diag_detail.push_back(']');
            }
            ComPtr<IDxcBlobEncoding> err_blob;
            if (SUCCEEDED(val_result->GetErrorBuffer(&err_blob)) && err_blob &&
                err_blob->GetBufferSize() > 0) {
                diag_detail.append(": ");
                diag_detail.append(
                    static_cast<const char*>(err_blob->GetBufferPointer()),
                    (std::min<std::size_t>)(err_blob->GetBufferSize(), 256u));
            }
            core::CompatibilityDiagnostics::instance().record(
                core::DiagnosticCategory::UnsupportedShaderConstruct,
                core::ErrorCategory::InvalidArgument,
                "pz_graphics::ExternalDxilIngestor",
                diag_detail,
                static_cast<std::uint32_t>(val_status));
            impl_->validations_failed.fetch_add(1, std::memory_order_relaxed);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "external DXIL failed IDxcValidator cryptographic/structural validation",
                static_cast<std::uint32_t>(val_status)));
        }

        // Step 4: Extract SFI0 feature flags + ISG1/OSG1 signatures (always present, even with -Qstrip_reflect!).
        if (const DxbcPartView* sfi0 = container.find_part(make_fourcc('S', 'F', 'I', '0'));
            sfi0 != nullptr && sfi0->payload.size() >= 8u) {
            const std::uint64_t flags = read_u64_le(sfi0->payload, 0u);
            meta.uses_native_16bit = (flags & kSfiNative16BitOps) != 0ULL;
            meta.uses_wave_intrinsics = (flags & kSfiWaveOps) != 0ULL;
            meta.uses_resource_descriptor_heap = (flags & kSfiResourceDescriptorHeapIndexing) != 0ULL;
            meta.uses_sampler_descriptor_heap = (flags & kSfiSamplerDescriptorHeapIndexing) != 0ULL;
        }
        if (const DxbcPartView* isg1 = container.find_part(make_fourcc('I', 'S', 'G', '1')); isg1 != nullptr) {
            parse_sig1_chunk(isg1->payload, meta.input_signature);
        }
        if (const DxbcPartView* osg1 = container.find_part(make_fourcc('O', 'S', 'G', '1')); osg1 != nullptr) {
            parse_sig1_chunk(osg1->payload, meta.output_signature);
        }

        // Step 5: Attempt full COM IDxcContainerReflection -> ID3D12ShaderReflection when STAT is present.
        const bool has_stat = container.find_part(make_fourcc('S', 'T', 'A', 'T')) != nullptr;
        bool refl_extracted = false;
        if (has_stat) {
            ComPtr<IDxcContainerReflection> container_refl;
            if (SUCCEEDED(sdk.compiler_create_instance(
                    CLSID_DxcContainerReflection, IID_PPV_ARGS(&container_refl))) &&
                container_refl && SUCCEEDED(container_refl->Load(pinned_blob.Get()))) {
                UINT32 part_idx = 0;
                if (SUCCEEDED(container_refl->FindFirstPartKind(
                        make_fourcc('D', 'X', 'I', 'L'), &part_idx))) {
                    ComPtr<ID3D12ShaderReflection> shader_refl;
                    if (SUCCEEDED(container_refl->GetPartReflection(
                            part_idx, IID_PPV_ARGS(&shader_refl))) &&
                        shader_refl) {
                        refl_extracted = true;
                        D3D12_SHADER_DESC sdesc{};
                        if (SUCCEEDED(shader_refl->GetDesc(&sdesc))) {
                            if (meta.stage == GuestShaderStage::Compute) {
                                UINT tx = 1, ty = 1, tz = 1;
                                (void)shader_refl->GetThreadGroupSize(&tx, &ty, &tz);
                                meta.compute_threads = {tx, ty, tz};
                            }

                            const UINT64 req_flags = shader_refl->GetRequiresFlags();
                            if ((req_flags & D3D_SHADER_REQUIRES_NATIVE_16BIT_OPS) != 0ULL) {
                                meta.uses_native_16bit = true;
                            }
                            if ((req_flags & D3D_SHADER_REQUIRES_WAVE_OPS) != 0ULL) {
                                meta.uses_wave_intrinsics = true;
                            }
#ifdef D3D_SHADER_REQUIRES_RESOURCE_DESCRIPTOR_HEAP_INDEXING
                            if ((req_flags & D3D_SHADER_REQUIRES_RESOURCE_DESCRIPTOR_HEAP_INDEXING) != 0ULL) {
                                meta.uses_resource_descriptor_heap = true;
                            }
#endif
#ifdef D3D_SHADER_REQUIRES_SAMPLER_DESCRIPTOR_HEAP_INDEXING
                            if ((req_flags & D3D_SHADER_REQUIRES_SAMPLER_DESCRIPTOR_HEAP_INDEXING) != 0ULL) {
                                meta.uses_sampler_descriptor_heap = true;
                            }
#endif
                            meta.bound_resources.reserve(sdesc.BoundResources);
                            for (UINT i = 0; i < sdesc.BoundResources; ++i) {
                                D3D12_SHADER_INPUT_BIND_DESC rbd{};
                                if (SUCCEEDED(shader_refl->GetResourceBindingDesc(i, &rbd))) {
                                    meta.bound_resources.push_back(DxilBoundResource{
                                        .kind = map_d3d_input_type(rbd),
                                        .shader_register = rbd.BindPoint,
                                        .register_space = rbd.Space,
                                        .bind_count = rbd.BindCount,
                                        .unbounded = (rbd.BindCount == 0u),
                                        .name = rbd.Name ? std::string(rbd.Name) : std::string{},
                                    });
                                }
                            }

                            if (meta.input_signature.empty() && sdesc.InputParameters > 0u) {
                                meta.input_signature.reserve(sdesc.InputParameters);
                                for (UINT i = 0; i < sdesc.InputParameters; ++i) {
                                    D3D12_SIGNATURE_PARAMETER_DESC spd{};
                                    if (SUCCEEDED(shader_refl->GetInputParameterDesc(i, &spd))) {
                                        meta.input_signature.push_back(DxilSignatureElement{
                                            .semantic_name = spd.SemanticName ? std::string(spd.SemanticName) : std::string{},
                                            .semantic_index = spd.SemanticIndex,
                                            .component_type = static_cast<std::uint32_t>(spd.ComponentType),
                                            .mask = spd.Mask,
                                            .system_value_type = static_cast<std::uint32_t>(spd.SystemValueType),
                                        });
                                    }
                                }
                            }
                            if (meta.output_signature.empty() && sdesc.OutputParameters > 0u) {
                                meta.output_signature.reserve(sdesc.OutputParameters);
                                for (UINT i = 0; i < sdesc.OutputParameters; ++i) {
                                    D3D12_SIGNATURE_PARAMETER_DESC spd{};
                                    if (SUCCEEDED(shader_refl->GetOutputParameterDesc(i, &spd))) {
                                        meta.output_signature.push_back(DxilSignatureElement{
                                            .semantic_name = spd.SemanticName ? std::string(spd.SemanticName) : std::string{},
                                            .semantic_index = spd.SemanticIndex,
                                            .component_type = static_cast<std::uint32_t>(spd.ComponentType),
                                            .mask = spd.Mask,
                                            .system_value_type = static_cast<std::uint32_t>(spd.SystemValueType),
                                        });
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        if (!refl_extracted) {
            if (!has_stat) {
                meta.reflection_stripped = true;
                impl_->stripped_reflection_ingested.fetch_add(1, std::memory_order_relaxed);
            }
            if (const DxbcPartView* psv0 = container.find_part(make_fourcc('P', 'S', 'V', '0'));
                psv0 != nullptr) {
                parse_psv0_chunk(psv0->payload, meta);
            }
        } else if (const DxbcPartView* psv0 = container.find_part(make_fourcc('P', 'S', 'V', '0'));
                   psv0 != nullptr && meta.min_expected_wave_lane_count == 0u) {
            if (psv0->payload.size() >= 24u) {
                meta.min_expected_wave_lane_count = read_u32_le(psv0->payload, 20u);
            }
        }

        summarize_ps_outputs(meta);

        const std::uint64_t val_ns = core::elapsed_between(t0, core::MonotonicClock::now()).nanoseconds;
        impl_->total_validation_time_ns.fetch_add(val_ns, std::memory_order_relaxed);
        impl_->validations_succeeded.fetch_add(1, std::memory_order_relaxed);

        IngestedDxilArtifact art{};
        art.dxil_bytes.assign(dxil_bytes.begin(), dxil_bytes.end());
        art.metadata = std::move(meta);
        art.validation_time_ns = val_ns;
        art.cache_hit = false;
        art.validator_passed = true;

        {
            std::unique_lock lock(impl_->cache_mutex);
            impl_->cache.emplace(key, art);
        }
        return art;
    } catch (...) {
        impl_->validations_failed.fetch_add(1, std::memory_order_relaxed);
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "exception during external DXIL ingestion/validation"));
    }
}

core::Result<IngestedDxilArtifact> ExternalDxilIngestor::ingest_dxil_file(
    std::string_view file_path) noexcept {
    if (file_path.empty()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "ingest_dxil_file requires non-empty file_path"));
    }
    try {
        std::string path_str(file_path);
        std::ifstream ifs(path_str, std::ios::binary | std::ios::ate);
        if (!ifs.is_open()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "failed to open external DXIL file"));
        }
        const auto end_pos = ifs.tellg();
        if (end_pos <= 0) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "external DXIL file is empty"));
        }
        std::vector<std::byte> buf(static_cast<std::size_t>(end_pos));
        ifs.seekg(0, std::ios::beg);
        if (!ifs.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()))) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "failed to read external DXIL file"));
        }
        return ingest_dxil_bytes(buf, file_path);
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "exception reading external DXIL file"));
    }
}

bool ExternalDxilIngestor::is_validator_loaded() const noexcept {
    return impl_ && impl_->validator_loaded;
}

ExternalDxilIngestorMetrics ExternalDxilIngestor::metrics() const noexcept {
    ExternalDxilIngestorMetrics m{};
    if (!impl_) {
        return m;
    }
    m.cache_hits = impl_->cache_hits.load(std::memory_order_relaxed);
    m.cache_misses = impl_->cache_misses.load(std::memory_order_relaxed);
    m.validations_succeeded = impl_->validations_succeeded.load(std::memory_order_relaxed);
    m.validations_failed = impl_->validations_failed.load(std::memory_order_relaxed);
    m.unsupported_stage_rejections = impl_->unsupported_stage_rejections.load(std::memory_order_relaxed);
    m.stripped_reflection_ingested = impl_->stripped_reflection_ingested.load(std::memory_order_relaxed);
    m.total_validation_time_ns = impl_->total_validation_time_ns.load(std::memory_order_relaxed);
    m.dxil_validator_loaded = impl_->validator_loaded;
    {
        std::shared_lock lock(impl_->cache_mutex);
        m.cached_entries = impl_->cache.size();
    }
    m.contention = impl_->cache_mutex.snapshot();
    return m;
}

void ExternalDxilIngestor::clear_cache() noexcept {
    if (!impl_) {
        return;
    }
    std::unique_lock lock(impl_->cache_mutex);
    impl_->cache.clear();
}

// =============================================================================
// External DXIL Pipeline Reconstruction Helpers (ADR-043)
// =============================================================================

namespace {

void append_dxil_bound_resources(
    const std::vector<DxilBoundResource>& resources,
    ShaderVisibility vis,
    bool skip_b0_constants,
    std::vector<RootParamDesc>& out_params,
    std::vector<StaticSamplerDesc>& out_samplers) {
    for (const auto& r : resources) {
        if (skip_b0_constants && r.kind == IrResourceKind::ConstantBuffer &&
            r.shader_register == 0u && r.register_space == 0u) {
            continue;
        }
        if (r.kind == IrResourceKind::Sampler) {
            bool found = false;
            for (auto& s : out_samplers) {
                if (s.shader_register == r.shader_register && s.register_space == r.register_space) {
                    if (s.visibility != vis) s.visibility = ShaderVisibility::All;
                    found = true;
                    break;
                }
            }
            if (!found) {
                out_samplers.push_back(StaticSamplerDesc{
                    .shader_register = r.shader_register,
                    .register_space = r.register_space,
                    .linear_filter = true,
                    .anisotropic = false,
                    .max_anisotropy = 1u,
                    .clamp_address = false,
                    .visibility = vis,
                });
            }
            continue;
        }

        RootParamKind kind = RootParamKind::Cbv;
        switch (r.kind) {
            case IrResourceKind::ConstantBuffer: kind = RootParamKind::Cbv; break;
            case IrResourceKind::Texture2D:
            case IrResourceKind::Texture2DArray:
            case IrResourceKind::StructuredBuffer:
            case IrResourceKind::ByteAddressBuffer:
                kind = RootParamKind::DescriptorTableSrv;
                break;
            case IrResourceKind::RWTexture2D:
            case IrResourceKind::RWStructuredBuffer:
            case IrResourceKind::RWByteAddressBuffer:
                kind = RootParamKind::DescriptorTableUav;
                break;
            case IrResourceKind::Sampler:
                break;
        }

        bool merged = false;
        for (auto& p : out_params) {
            if (p.kind == kind && p.shader_register == r.shader_register &&
                p.register_space == r.register_space) {
                if (p.visibility != vis) p.visibility = ShaderVisibility::All;
                p.unbounded_descriptor_table = p.unbounded_descriptor_table || r.unbounded;
                p.volatile_descriptors = p.volatile_descriptors || r.unbounded;
                merged = true;
                break;
            }
        }
        if (!merged) {
            out_params.push_back(RootParamDesc{
                .kind = kind,
                .shader_register = r.shader_register,
                .register_space = r.register_space,
                .count = r.unbounded ? 0u : (std::max<std::uint32_t>)(r.bind_count, 1u),
                .visibility = vis,
                .unbounded_descriptor_table = r.unbounded,
                .volatile_descriptors = r.unbounded,
            });
        }
    }
}

}  // namespace

core::Result<ReconstructedGraphicsPipeline> reconstruct_graphics_from_dxil(
    const IngestedDxilArtifact& vs,
    const IngestedDxilArtifact& ps,
    const GuestRenderStateDesc& state,
    std::uint32_t root_constant_dwords) noexcept {
    if (!vs.validator_passed || !ps.validator_passed ||
        vs.dxil_bytes.empty() || ps.dxil_bytes.empty()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "reconstruct_graphics_from_dxil requires validated VS and PS DXIL artifacts"));
    }
    if (vs.metadata.stage != GuestShaderStage::Vertex ||
        ps.metadata.stage != GuestShaderStage::Pixel) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "reconstruct_graphics_from_dxil requires Vertex + Pixel shader stages"));
    }
    if (state.num_render_targets > 8u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "num_render_targets cannot exceed 8"));
    }

    try {
        ReconstructedGraphicsPipeline out{};
        out.root_signature_desc.debug_name = state.debug_name + "_dxil_rs";
        out.root_signature_desc.cbv_srv_uav_heap_directly_indexed =
            vs.metadata.uses_resource_descriptor_heap || ps.metadata.uses_resource_descriptor_heap;
        out.root_signature_desc.sampler_heap_directly_indexed =
            vs.metadata.uses_sampler_descriptor_heap || ps.metadata.uses_sampler_descriptor_heap;

        if (root_constant_dwords > 0u) {
            out.root_signature_desc.params.push_back(RootParamDesc{
                .kind = RootParamKind::Constants32Bit,
                .shader_register = 0u,
                .register_space = 0u,
                .count = root_constant_dwords,
                .visibility = ShaderVisibility::All,
            });
        }

        std::vector<StaticSamplerDesc> auto_samplers;
        append_dxil_bound_resources(
            vs.metadata.bound_resources,
            ShaderVisibility::Vertex,
            root_constant_dwords > 0u,
            out.root_signature_desc.params,
            auto_samplers);
        append_dxil_bound_resources(
            ps.metadata.bound_resources,
            ShaderVisibility::Pixel,
            root_constant_dwords > 0u,
            out.root_signature_desc.params,
            auto_samplers);

        out.root_signature_desc.static_samplers =
            state.static_samplers.empty() ? std::move(auto_samplers) : state.static_samplers;

        std::vector<InputElementDesc> layout = state.input_layout;
        if (layout.empty()) {
            for (const auto& el : vs.metadata.input_signature) {
                if (is_sv_semantic(el.semantic_name)) {
                    continue;
                }
                layout.push_back(InputElementDesc{
                    .semantic_name = el.semantic_name,
                    .semantic_index = el.semantic_index,
                    .dxgi_format = dxgi_format_for_sig_element(el),
                    .input_slot = 0u,
                    .aligned_byte_offset = 0xFFFFFFFFu,
                    .per_instance = false,
                    .instance_step_rate = 0u,
                });
            }
        }
        out.root_signature_desc.allow_input_assembler = !layout.empty();

        auto& pso = out.pipeline_desc;
        pso.kind = PipelineKind::Graphics;
        pso.vs_dxil = vs.dxil_bytes;
        pso.ps_dxil = ps.dxil_bytes;
        pso.input_layout = std::move(layout);
        pso.rtv_formats = state.rtv_formats;
        pso.num_render_targets = state.num_render_targets;
        pso.dsv_format = state.dsv_format;
        pso.depth_enable = state.depth_enable;
        pso.depth_write = state.depth_write;
        pso.depth_func = state.depth_func;
        pso.stencil_enable = state.stencil_enable;
        pso.stencil_read_mask = state.stencil_read_mask;
        pso.stencil_write_mask = state.stencil_write_mask;
        pso.front_stencil = state.front_stencil;
        pso.back_stencil = state.back_stencil;
        pso.blend_enable = state.blend_enable;
        pso.independent_blend_enable = state.independent_blend_enable;
        pso.rt_blends = state.rt_blends;
        pso.cull_mode = state.cull_mode;
        pso.wireframe = state.wireframe;
        pso.front_counter_clockwise = state.front_counter_clockwise;
        pso.depth_bias = state.depth_bias;
        pso.slope_scaled_depth_bias = state.slope_scaled_depth_bias;
        pso.depth_bias_clamp = state.depth_bias_clamp;
        pso.primitive_topology_type = state.primitive_topology_type;
        pso.debug_name = state.debug_name;
        return out;
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "out of memory reconstructing graphics pipeline from external DXIL"));
    }
}

core::Result<ReconstructedComputePipeline> reconstruct_compute_from_dxil(
    const IngestedDxilArtifact& cs,
    std::uint32_t root_constant_dwords,
    std::string_view debug_name) noexcept {
    if (!cs.validator_passed || cs.dxil_bytes.empty() ||
        cs.metadata.stage != GuestShaderStage::Compute) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "reconstruct_compute_from_dxil requires a validated Compute DXIL artifact"));
    }

    try {
        ReconstructedComputePipeline out{};
        out.root_signature_desc.allow_input_assembler = false;
        out.root_signature_desc.debug_name = std::string(debug_name) + "_dxil_cs_rs";
        out.root_signature_desc.cbv_srv_uav_heap_directly_indexed =
            cs.metadata.uses_resource_descriptor_heap;
        out.root_signature_desc.sampler_heap_directly_indexed =
            cs.metadata.uses_sampler_descriptor_heap;

        if (root_constant_dwords > 0u) {
            out.root_signature_desc.params.push_back(RootParamDesc{
                .kind = RootParamKind::Constants32Bit,
                .shader_register = 0u,
                .register_space = 0u,
                .count = root_constant_dwords,
                .visibility = ShaderVisibility::All,
            });
        }

        std::vector<StaticSamplerDesc> auto_samplers;
        append_dxil_bound_resources(
            cs.metadata.bound_resources,
            ShaderVisibility::All,
            root_constant_dwords > 0u,
            out.root_signature_desc.params,
            auto_samplers);
        out.root_signature_desc.static_samplers = std::move(auto_samplers);

        out.pipeline_desc.kind = PipelineKind::Compute;
        out.pipeline_desc.cs_dxil = cs.dxil_bytes;
        out.pipeline_desc.debug_name = std::string(debug_name);
        return out;
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "out of memory reconstructing compute pipeline from external DXIL"));
    }
}

namespace {
std::atomic<bool> g_signing_unavailable_for_testing{false};
}  // namespace

void set_dxil_signing_unavailable_for_testing(bool unavailable) noexcept {
    g_signing_unavailable_for_testing.store(unavailable, std::memory_order_relaxed);
}

core::Result<std::vector<std::byte>> validate_and_sign_dxil_container(
    std::span<const std::byte> container, std::string* refusal_text) noexcept {
    auto refuse = [&](core::ErrorCategory category, const char* message,
                      std::string_view detail = {}, std::uint32_t os_code = 0) -> core::Result<std::vector<std::byte>> {
        if (refusal_text != nullptr) {
            try {
                *refusal_text = message;
                if (!detail.empty()) {
                    refusal_text->append(": ");
                    refusal_text->append(detail);
                }
            } catch (...) {
            }
        }
        return std::unexpected(core::Error::make(category, message, os_code));
    };
    if (container.size() < 32u || container.size() > 0x7FFF'FFFFu) {
        return refuse(core::ErrorCategory::InvalidArgument, "container to sign is empty, truncated or too large");
    }
    auto& sdk = DxilSdkRuntime::instance();
    if (g_signing_unavailable_for_testing.load(std::memory_order_relaxed) || !sdk.ensure_loaded() ||
        sdk.dxil_create_instance == nullptr || sdk.compiler_create_instance == nullptr) {
        return refuse(core::ErrorCategory::UnsupportedFeature,
                      "dxil.dll IDxcValidator runtime unavailable: the container cannot be validated and signed");
    }
    try {
        ComPtr<IDxcUtils> utils;
        HRESULT hr = sdk.compiler_create_instance(CLSID_DxcUtils, IID_PPV_ARGS(&utils));
        if (FAILED(hr) || !utils) {
            return refuse(core::ErrorCategory::PlatformWin32, "DxcCreateInstance(CLSID_DxcUtils) failed",
                          {}, static_cast<std::uint32_t>(hr));
        }
        // A private, writable copy owned by the blob: the validator edits it in place.
        ComPtr<IDxcBlobEncoding> blob;
        hr = utils->CreateBlob(container.data(), static_cast<UINT32>(container.size()), DXC_CP_ACP, &blob);
        if (FAILED(hr) || !blob) {
            return refuse(core::ErrorCategory::PlatformWin32, "IDxcUtils::CreateBlob failed",
                          {}, static_cast<std::uint32_t>(hr));
        }
        ComPtr<IDxcValidator> validator;
        hr = sdk.dxil_create_instance(CLSID_DxcValidator, IID_PPV_ARGS(&validator));
        if (FAILED(hr) || !validator) {
            return refuse(core::ErrorCategory::PlatformWin32,
                          "DxcCreateInstance(CLSID_DxcValidator) from dxil.dll failed",
                          {}, static_cast<std::uint32_t>(hr));
        }
        ComPtr<IDxcOperationResult> result;
        hr = validator->Validate(blob.Get(), DxcValidatorFlags_InPlaceEdit, &result);
        if (FAILED(hr) || !result) {
            return refuse(core::ErrorCategory::InvalidArgument, "IDxcValidator::Validate invocation failed",
                          {}, static_cast<std::uint32_t>(hr));
        }
        HRESULT status = E_FAIL;
        (void)result->GetStatus(&status);
        if (FAILED(status)) {
            std::string text;
            ComPtr<IDxcBlobEncoding> err;
            if (SUCCEEDED(result->GetErrorBuffer(&err)) && err && err->GetBufferSize() > 0) {
                text.assign(static_cast<const char*>(err->GetBufferPointer()),
                            (std::min<std::size_t>)(err->GetBufferSize(), 1024u));
            }
            return refuse(core::ErrorCategory::InvalidArgument,
                          "IDxcValidator refused the container (validation failed)", text,
                          static_cast<std::uint32_t>(status));
        }
        if (blob->GetBufferSize() != container.size()) {
            return refuse(core::ErrorCategory::InvalidState,
                          "IDxcValidator changed the container size during in-place signing");
        }
        std::vector<std::byte> out(container.size());
        std::memcpy(out.data(), blob->GetBufferPointer(), out.size());
        return out;
    } catch (...) {
        return refuse(core::ErrorCategory::OutOfMemory, "out of memory signing the container");
    }
}

}  // namespace pz::graphics
