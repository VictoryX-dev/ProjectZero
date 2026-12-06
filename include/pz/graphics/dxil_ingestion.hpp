// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/graphics/d3d12_device.hpp"
#include "pz/graphics/shader_translation.hpp"
#include "pz/memory/os_memory_interface.hpp"

namespace pz::graphics {

// =============================================================================
// Milestone 9 External Precompiled DXIL Ingestion & SM 6.6+ Reflection (ADR-043)
// =============================================================================

struct DxilBoundResource {
    IrResourceKind kind{IrResourceKind::ConstantBuffer};
    std::uint32_t shader_register{0};
    std::uint32_t register_space{0};
    std::uint32_t bind_count{1};
    bool unbounded{false};
    std::string name{};
};

struct DxilSignatureElement {
    std::string semantic_name{};
    std::uint32_t semantic_index{0};
    std::uint32_t component_type{3};  // D3D_REGISTER_COMPONENT_FLOAT32 = 3
    std::uint8_t mask{0x0Fu};
    std::uint32_t system_value_type{0};
};

struct DxilShaderMetadata {
    GuestShaderStage stage{GuestShaderStage::Vertex};
    std::uint32_t shader_model_major{6};
    std::uint32_t shader_model_minor{0};
    std::uint64_t dxil_hash_lo{0};
    std::uint64_t dxil_hash_hi{0};
    std::vector<DxilSignatureElement> input_signature{};
    std::vector<DxilSignatureElement> output_signature{};
    std::vector<DxilBoundResource> bound_resources{};
    std::array<std::uint32_t, 3> compute_threads{1, 1, 1};
    bool uses_resource_descriptor_heap{false};
    bool uses_sampler_descriptor_heap{false};
    bool uses_wave_intrinsics{false};
    bool uses_native_16bit{false};
    bool reflection_stripped{false};
    bool writes_depth{false};
    std::uint8_t rtv_output_mask{0};
    std::uint32_t min_expected_wave_lane_count{0};
};

struct IngestedDxilArtifact {
    std::vector<std::byte> dxil_bytes{};
    DxilShaderMetadata metadata{};
    std::uint64_t validation_time_ns{0};
    bool cache_hit{false};
    bool validator_passed{false};
};

struct ExternalDxilIngestorMetrics {
    std::uint64_t cache_hits{0};
    std::uint64_t cache_misses{0};
    std::uint64_t validations_succeeded{0};
    std::uint64_t validations_failed{0};
    std::uint64_t unsupported_stage_rejections{0};
    std::uint64_t stripped_reflection_ingested{0};
    std::uint64_t total_validation_time_ns{0};
    std::uint64_t cached_entries{0};
    bool dxil_validator_loaded{false};
    memory::LockContentionSnapshot contention{};
};

struct DxilIngestorOptions {
    // Default false preserves M9 regression tests expecting Library/Mesh/Amplification rejection.
    // Set true (M10 ADR-049/050) to ingest DXR lib_6_3..6_6 and Mesh/Amplification ms_6_5+/as_6_5+.
    bool allow_m10_raytracing_and_mesh{false};
};

// Lock Level 0.46 cache (never held across IDxcValidator::Validate or reflection).
// Ingests externally compiled DXBC/DXIL containers (SM 6.0 through SM 6.7, VS/PS/CS,
// and optionally M10 DXR Library / Mesh / Amplification when opted in via DxilIngestorOptions),
// validates cryptographically via in-process Windows SDK dxil.dll IDxcValidator, extracts
// shader metadata via IDxcContainerReflection/ID3D12ShaderReflection + PSV0/ISG1/OSG1
// chunk fallback (handling -Qstrip_reflect binaries cleanly), and deterministically rejects
// unsupported stages with CompatibilityDiagnostics.
class ExternalDxilIngestor {
public:
    [[nodiscard]] static core::Result<std::unique_ptr<ExternalDxilIngestor>> create(
        const D3d12DeviceContext* device = nullptr) noexcept;

    [[nodiscard]] static core::Result<std::unique_ptr<ExternalDxilIngestor>> create_with_options(
        const D3d12DeviceContext* device,
        const DxilIngestorOptions& options) noexcept;

    ~ExternalDxilIngestor() noexcept;

    ExternalDxilIngestor(const ExternalDxilIngestor&) = delete;
    ExternalDxilIngestor& operator=(const ExternalDxilIngestor&) = delete;

    [[nodiscard]] core::Result<IngestedDxilArtifact> ingest_dxil_bytes(
        std::span<const std::byte> dxil_bytes,
        std::string_view debug_label = {}) noexcept;

    [[nodiscard]] core::Result<IngestedDxilArtifact> ingest_dxil_file(
        std::string_view file_path) noexcept;

    [[nodiscard]] bool is_validator_loaded() const noexcept;
    [[nodiscard]] ExternalDxilIngestorMetrics metrics() const noexcept;
    void clear_cache() noexcept;

private:
    struct Impl;
    struct ImplDeleter {
        void operator()(Impl* p) const noexcept;
    };

    explicit ExternalDxilIngestor(std::unique_ptr<Impl, ImplDeleter> impl) noexcept;

    std::unique_ptr<Impl, ImplDeleter> impl_{nullptr};
};

// Validates a DXIL container with the real validator (dxil.dll IDxcValidator) and signs it:
// the validator is run with DxcValidatorFlags_InPlaceEdit on a private copy of `container`,
// which then carries the digest the validator computed. Nothing is computed here: a container
// the validator refuses, or an environment without dxil.dll, yields an error and no bytes (no
// fallback digest). `refusal_text`, when given, receives the validator's own error text (or the
// reason the validator could not run), which core::Error cannot carry (its message is
// non-owning).
[[nodiscard]] core::Result<std::vector<std::byte>> validate_and_sign_dxil_container(
    std::span<const std::byte> container,
    std::string* refusal_text = nullptr) noexcept;

// Test seam: makes validate_and_sign_dxil_container behave as if dxil.dll could not be loaded
// (process-wide; the ingestor itself is unaffected). Never set outside tests.
void set_dxil_signing_unavailable_for_testing(bool unavailable) noexcept;

// Reconstructs canonical RootSignatureDesc + GraphicsPipelineDesc/ComputePipelineDesc directly
// from externally ingested DXIL artifacts (auto-enabling SM 6.6 dynamic heap indexing flags).
[[nodiscard]] core::Result<ReconstructedGraphicsPipeline> reconstruct_graphics_from_dxil(
    const IngestedDxilArtifact& vs,
    const IngestedDxilArtifact& ps,
    const GuestRenderStateDesc& state,
    std::uint32_t root_constant_dwords = 0) noexcept;

[[nodiscard]] core::Result<ReconstructedComputePipeline> reconstruct_compute_from_dxil(
    const IngestedDxilArtifact& cs,
    std::uint32_t root_constant_dwords = 0,
    std::string_view debug_name = {}) noexcept;

}  // namespace pz::graphics
