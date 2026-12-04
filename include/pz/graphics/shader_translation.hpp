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
#include "pz/graphics/graphics_types.hpp"
#include "pz/graphics/pipeline_cache.hpp"
#include "pz/memory/os_memory_interface.hpp"

namespace pz::graphics {

// =============================================================================
// Clean-Room Guest Shader IR ("PZSH" v1 + FNV-1a64 CRC) — ADR-037
// =============================================================================

inline constexpr char kPzshMagic[4] = {'P', 'Z', 'S', 'H'};
inline constexpr std::uint32_t kPzshFormatVersion = 1u;
inline constexpr std::uint32_t kMaxIrTempRegisters = 128u;
inline constexpr std::uint32_t kMaxIrInstructions = 8192u;
inline constexpr std::uint32_t kMaxIrParams = 32u;
inline constexpr std::uint32_t kMaxIrResources = 64u;

enum class GuestShaderStage : std::uint8_t {
    Vertex = 0,
    Pixel = 1,
    Compute = 2,
    // Deterministically rejected stages (ADR-037)
    Geometry = 3,
    Hull = 4,
    Domain = 5,
    Amplification = 6,
    Mesh = 7,
    Raytracing = 8,
};

enum class IrSemantic : std::uint8_t {
    Position = 0,
    Normal = 1,
    TexCoord = 2,
    Color = 3,
    Tangent = 4,
    SvVertexId = 5,
    SvInstanceId = 6,
    SvPosition = 7,
    SvTarget = 8,
    SvDepth = 9,
    SvDispatchThreadId = 10,
    SvGroupThreadId = 11,
    SvGroupId = 12,
    SvIsFrontFace = 13,
};

enum class IrValueType : std::uint8_t {
    Float4 = 0,
    Uint4 = 1,
    Int4 = 2,
    Float = 3,
};

enum class IrInterpolationMode : std::uint8_t {
    Linear = 0,
    NoInterpolation = 1,
    LinearCentroid = 2,
    LinearNoPerspective = 3,
};

enum class IrResourceKind : std::uint8_t {
    ConstantBuffer = 0,
    Texture2D = 1,
    Texture2DArray = 2,
    StructuredBuffer = 3,
    ByteAddressBuffer = 4,
    RWTexture2D = 5,
    RWStructuredBuffer = 6,
    RWByteAddressBuffer = 7,
    Sampler = 8,
};

struct IrSignatureParam {
    IrSemantic semantic{IrSemantic::Position};
    std::uint32_t semantic_index{0};
    IrValueType value_type{IrValueType::Float4};
    IrInterpolationMode interpolation{IrInterpolationMode::Linear};

    [[nodiscard]] constexpr bool operator==(const IrSignatureParam&) const noexcept = default;
};

struct IrResourceDecl {
    IrResourceKind kind{IrResourceKind::ConstantBuffer};
    std::uint32_t shader_register{0};
    std::uint32_t register_space{0};
    std::uint32_t stride_or_cbv_vec4_count{16};

    [[nodiscard]] constexpr bool operator==(const IrResourceDecl&) const noexcept = default;
};

enum class IrOpcode : std::uint16_t {
    // Arithmetic & Vector
    Mov = 0,
    Add = 1,
    Sub = 2,
    Mul = 3,
    Mad = 4,
    Div = 5,
    Rcp = 6,
    Rsqrt = 7,
    Sqrt = 8,
    Abs = 9,
    Neg = 10,
    Frac = 11,
    Floor = 12,
    Min = 13,
    Max = 14,
    Saturate = 15,
    Lerp = 16,
    Dp2 = 17,
    Dp3 = 18,
    Dp4 = 19,
    Sin = 20,
    Cos = 21,
    Pow = 22,
    Exp2 = 23,
    Log2 = 24,
    Ftoi = 25,
    Itof = 26,
    Utof = 27,
    BitAnd = 28,
    BitOr = 29,
    BitXor = 30,
    ShiftLeft = 31,
    ShiftRightU32 = 32,

    // Comparison & Selection
    CmpLt = 33,
    CmpLe = 34,
    CmpEq = 35,
    CmpGe = 36,
    Select = 37,

    // Memory & Sampling
    LoadCbvVec4 = 38,
    SampleTex2D = 39,
    SampleTex2DLevel = 40,
    LoadTex2D = 41,
    LoadByteBuffer4 = 42,
    StoreByteBuffer4 = 43,
    LoadStructElem = 44,
    StoreStructElem = 45,
    AtomicAddU32 = 46,

    // Control & Sync
    DiscardIfNegative = 47,     // Pixel stage only
    GroupBarrierWithSync = 48,  // Compute stage only
    Return = 49,

    // Explicit Unsupported Opcodes (>= 0xFF00 -> deterministic UnsupportedFeature + diagnostic)
    WaveMatrixMultiplyUnsupported = 0xFF00u,
    RayQueryInlineUnsupported = 0xFF01u,
    QuadReadAcrossUnsupported = 0xFF02u,
};

enum class IrOperandKind : std::uint8_t {
    Unused = 0,
    TempReg = 1,
    InputParam = 2,
    OutputParam = 3,
    ImmediateF32x4 = 4,
    ImmediateU32x4 = 5,
    ResourceSlot = 6,
};

struct IrOperand {
    IrOperandKind kind{IrOperandKind::Unused};
    std::uint32_t index{0};
    std::array<std::uint8_t, 4> swizzle{0, 1, 2, 3};  // 0=x, 1=y, 2=z, 3=w
    bool negate{false};
    bool abs{false};
    std::array<float, 4> imm_f32{0.0f, 0.0f, 0.0f, 0.0f};
    std::array<std::uint32_t, 4> imm_u32{0, 0, 0, 0};

    [[nodiscard]] static constexpr IrOperand temp(
        std::uint32_t idx,
        std::uint8_t sx = 0,
        std::uint8_t sy = 1,
        std::uint8_t sz = 2,
        std::uint8_t sw = 3) noexcept {
        IrOperand op{};
        op.kind = IrOperandKind::TempReg;
        op.index = idx;
        op.swizzle = {sx, sy, sz, sw};
        return op;
    }

    [[nodiscard]] static constexpr IrOperand input(
        std::uint32_t idx,
        std::uint8_t sx = 0,
        std::uint8_t sy = 1,
        std::uint8_t sz = 2,
        std::uint8_t sw = 3) noexcept {
        IrOperand op{};
        op.kind = IrOperandKind::InputParam;
        op.index = idx;
        op.swizzle = {sx, sy, sz, sw};
        return op;
    }

    [[nodiscard]] static constexpr IrOperand output(std::uint32_t idx) noexcept {
        IrOperand op{};
        op.kind = IrOperandKind::OutputParam;
        op.index = idx;
        return op;
    }

    [[nodiscard]] static constexpr IrOperand imm_f4(float x, float y, float z, float w) noexcept {
        IrOperand op{};
        op.kind = IrOperandKind::ImmediateF32x4;
        op.imm_f32 = {x, y, z, w};
        return op;
    }

    [[nodiscard]] static constexpr IrOperand imm_u4(
        std::uint32_t x,
        std::uint32_t y = 0,
        std::uint32_t z = 0,
        std::uint32_t w = 0) noexcept {
        IrOperand op{};
        op.kind = IrOperandKind::ImmediateU32x4;
        op.imm_u32 = {x, y, z, w};
        return op;
    }

    [[nodiscard]] static constexpr IrOperand resource(std::uint32_t resource_decl_idx) noexcept {
        IrOperand op{};
        op.kind = IrOperandKind::ResourceSlot;
        op.index = resource_decl_idx;
        return op;
    }
};

struct IrInstruction {
    IrOpcode opcode{IrOpcode::Mov};
    IrOperand dst{};
    std::uint8_t write_mask{0x0Fu};  // bit 0=x, 1=y, 2=z, 3=w
    std::array<IrOperand, 3> src{};
    std::uint32_t aux_index{0};  // sampler resource slot or CBV/struct vec4 index
};

struct GuestShaderIrModule {
    GuestShaderStage stage{GuestShaderStage::Vertex};
    std::string entry_name{"main"};
    std::uint32_t num_temps{8};
    std::uint32_t compute_threads_x{1};
    std::uint32_t compute_threads_y{1};
    std::uint32_t compute_threads_z{1};
    std::vector<IrSignatureParam> inputs{};
    std::vector<IrSignatureParam> outputs{};
    std::vector<IrResourceDecl> resources{};
    std::vector<IrInstruction> instructions{};

    [[nodiscard]] static core::Result<std::vector<std::byte>> serialize(
        const GuestShaderIrModule& mod) noexcept;

    [[nodiscard]] static core::Result<GuestShaderIrModule> deserialize(
        std::span<const std::byte> pzsh_bytes) noexcept;
};

struct ShaderReflectionInfo {
    GuestShaderStage stage{GuestShaderStage::Vertex};
    std::uint64_t ir_hash_lo{0};
    std::uint64_t ir_hash_hi{0};
    std::vector<IrSignatureParam> inputs{};
    std::vector<IrSignatureParam> outputs{};
    std::vector<IrResourceDecl> resources{};
    std::array<std::uint32_t, 3> compute_threads{1, 1, 1};
    bool writes_depth{false};
    bool uses_discard{false};
    std::uint8_t rtv_output_mask{0};
};

struct TranslatedShaderArtifact {
    std::vector<std::byte> dxil_bytes{};
    std::string hlsl_debug_source{};
    ShaderReflectionInfo reflection{};
    std::uint64_t compile_time_ns{0};
    bool cache_hit{false};
};

struct ShaderTranslatorMetrics {
    std::uint64_t cache_hits{0};
    std::uint64_t cache_misses{0};
    std::uint64_t translations_failed{0};
    std::uint64_t unsupported_rejections{0};
    std::uint64_t total_compile_time_ns{0};
    std::uint64_t cached_entries{0};
    bool in_process_dxc_loaded{false};
    memory::LockContentionSnapshot contention{};
};

// Lock Level 0.46 cache (never held across IDxcCompiler3::Compile) — ADR-037.
class ShaderTranslator {
public:
    [[nodiscard]] static core::Result<std::unique_ptr<ShaderTranslator>> create() noexcept;

    ~ShaderTranslator() noexcept;

    ShaderTranslator(const ShaderTranslator&) = delete;
    ShaderTranslator& operator=(const ShaderTranslator&) = delete;

    // Structural verification: checks stage, opcodes, register bounds, swizzles, and stage rules.
    // Emits CompatibilityDiagnostics::UnsupportedShaderConstruct on unsupported stages/opcodes.
    [[nodiscard]] core::Status verify_ir(const GuestShaderIrModule& mod) const noexcept;

    // Lowers a verified GuestShaderIrModule into deterministic SM 6.0 HLSL source.
    [[nodiscard]] core::Result<std::string> lower_ir_to_hlsl(
        const GuestShaderIrModule& mod) const noexcept;

    // Verifies, lowers, compiles in-process via Windows SDK dxil.dll + dxcompiler.dll
    // (IDxcCompiler3, -WX -Ges -O3), validates the signed DXBC/DXIL container, and caches
    // by 128-bit canonical IR hash.
    [[nodiscard]] core::Result<TranslatedShaderArtifact> translate_module(
        const GuestShaderIrModule& mod) noexcept;

    [[nodiscard]] core::Result<TranslatedShaderArtifact> translate_pzsh_binary(
        std::span<const std::byte> pzsh_bytes) noexcept;

    // Direct in-process DXC SM 6.x compilation helper (returns signed DXIL container bytes).
    // shader_model_minor: 0 -> SM 6.0 (default, backward compatible), 6 -> SM 6.6, 7 -> SM 6.7.
    [[nodiscard]] core::Result<std::vector<std::byte>> compile_hlsl_in_process(
        std::string_view hlsl_source,
        GuestShaderStage stage,
        std::string_view entry_point = "main",
        std::uint32_t shader_model_minor = 0u) noexcept;

    [[nodiscard]] bool is_dxc_loaded() const noexcept;
    [[nodiscard]] ShaderTranslatorMetrics metrics() const noexcept;
    void clear_cache() noexcept;

private:
    struct Impl;
    struct ImplDeleter {
        void operator()(Impl* p) const noexcept;
    };

    explicit ShaderTranslator(std::unique_ptr<Impl, ImplDeleter> impl) noexcept;

    std::unique_ptr<Impl, ImplDeleter> impl_{nullptr};
};

// =============================================================================
// PipelineReconstructor: Synthesizes canonical RootSignatureDesc & PSO Descs
// =============================================================================

struct GuestRenderStateDesc {
    std::array<std::uint32_t, 8> rtv_formats{28u, 0, 0, 0, 0, 0, 0, 0};
    std::uint32_t num_render_targets{1};
    std::uint32_t dsv_format{0};
    bool depth_enable{false};
    bool depth_write{true};
    CompareFunc depth_func{CompareFunc::Less};
    bool stencil_enable{false};
    std::uint8_t stencil_read_mask{0xFFu};
    std::uint8_t stencil_write_mask{0xFFu};
    StencilFaceDesc front_stencil{};
    StencilFaceDesc back_stencil{};
    bool blend_enable{false};
    bool independent_blend_enable{false};
    std::array<RenderTargetBlendDesc, 8> rt_blends{};
    std::uint32_t cull_mode{3u};  // 1=NONE, 2=FRONT, 3=BACK
    bool wireframe{false};
    bool front_counter_clockwise{false};
    std::int32_t depth_bias{0};
    float slope_scaled_depth_bias{0.0f};
    float depth_bias_clamp{0.0f};
    std::uint32_t primitive_topology_type{3u};  // 3=TRIANGLE
    // Optional explicit vertex input layout; if empty, auto-synthesized from VS reflection inputs.
    std::vector<InputElementDesc> input_layout{};
    // Optional explicit static samplers; if empty, linear-wrap static samplers are emitted for each IrResourceKind::Sampler.
    std::vector<StaticSamplerDesc> static_samplers{};
    std::string debug_name{};
};

struct ReconstructedGraphicsPipeline {
    RootSignatureDesc root_signature_desc{};
    GraphicsPipelineDesc pipeline_desc{};
};

struct ReconstructedComputePipeline {
    RootSignatureDesc root_signature_desc{};
    ComputePipelineDesc pipeline_desc{};
};

class PipelineReconstructor {
public:
    // Reconstructs a canonical RootSignatureDesc + GraphicsPipelineDesc from translated VS/PS
    // artifacts and guest render state. Verifies VS->PS signature coverage and PS RTV mask match.
    [[nodiscard]] static core::Result<ReconstructedGraphicsPipeline> reconstruct_graphics(
        const TranslatedShaderArtifact& vs,
        const TranslatedShaderArtifact& ps,
        const GuestRenderStateDesc& state) noexcept;

    [[nodiscard]] static core::Result<ReconstructedComputePipeline> reconstruct_compute(
        const TranslatedShaderArtifact& cs,
        std::string_view debug_name = {}) noexcept;
};

}  // namespace pz::graphics
