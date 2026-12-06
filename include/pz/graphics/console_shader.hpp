// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/graphics/d3d12_device.hpp"
#include "pz/graphics/dxil_ingestion.hpp"
#include "pz/graphics/pipeline_cache.hpp"

namespace pz::graphics {

// =============================================================================
// Console shaders: "original bitcode" path (ADR-064; layouts adapted from
// ReVIctory crates/victory-shader: dxbc.rs, dxil.rs, native.rs; GPL-3.0-or-later).
//
// A console shader is a standard DXBC container whose DXIL part carries the LLVM
// bitcode plus console additions: an XDAT index after the program header listing
// blobs stored around the bitcode. The primary path removes the additions,
// rebuilds a standard container around the unmodified bitcode and feeds the
// existing ExternalDxilIngestor. Nothing is stripped silently: every addition is
// listed in the result.
// =============================================================================

// Kinds of XDAT index entries (ReVIctory native.rs, "Other kinds seen" list).
enum class ConsoleAdditionKind : std::uint32_t {
    ProgramAndBitcode = 0x07,    // program header + bitcode (or a stub when stripped)
    CompilerOptions = 0x0a,      // "xbop"
    PrecompiledRaw = 0x0c,       // "FSSM" blob, not packed
    PrecompiledPacked = 0x0d,    // "XBCH" wrapper, zlib-packed "FSSM"
    Table0e = 0x0e,              // a table not decoded by the reference
    ShaderHash = 0x10,           // 16-byte blob
    Blob12 = 0x12,               // 16-byte blob
    Unindexed = 0xFFFF'FFFFu,    // non-zero bytes around the bitcode that no index entry covers
    Unknown = 0xFFFF'FFFEu,      // kind value (see ConsoleAddition::raw_kind) not known
};

struct ConsoleAddition {
    ConsoleAdditionKind kind{ConsoleAdditionKind::Unknown};
    std::uint32_t raw_kind{0};
    std::uint32_t offset{0};  // relative to the start of the DXIL part payload
    std::uint32_t size{0};
};

struct ConsoleShaderDescription {
    // Container level.
    std::uint16_t container_version_major{0};
    std::uint16_t container_version_minor{0};
    std::uint32_t part_count{0};
    std::uint32_t dxil_part_index{0};
    bool has_accc_part{false};  // an "ACCC" part (native code from another compiler) exists

    // DXIL program header.
    std::uint16_t program_kind{0};  // 0 PS, 1 VS, 2 GS, 3 HS, 4 DS, 5 CS, 6 lib, ... 13 MS, 14 AS
    std::uint32_t shader_model_major{0};
    std::uint32_t shader_model_minor{0};
    std::uint32_t dxil_version{0};
    std::uint32_t program_size_bytes{0};
    std::uint32_t bitcode_offset_in_part{0};  // from the start of the DXIL part payload
    std::uint32_t bitcode_size{0};

    // Console additions.
    bool console_layout{false};  // bitcode not at the standard position / bytes around it
    bool has_xdat_index{false};
    std::uint32_t xdat_second_word{0};  // "0x24 seen" in the reference; meaning unconfirmed
    std::vector<ConsoleAddition> additions{};
    bool has_compiler_options{false};
    bool has_precompiled_programs{false};
};

// Reads a console (or standard) container. Bounds-checked; malformed input is an error.
[[nodiscard]] core::Result<ConsoleShaderDescription> read_console_shader(
    std::span<const std::byte> container) noexcept;

// Produces a standard DXIL container holding exactly the original bitcode bytes at the
// standard position (offset 16) with every other part preserved, sizes and offsets
// recomputed. The container digest field is copied as is (it is not recomputed here: the
// existing validator decides whether it is acceptable). A container without console
// additions is returned unchanged. A rebuilt container is NOT signed here:
// BitcodePassthroughBackend::translate signs it through validate_and_sign_dxil_container.
[[nodiscard]] core::Result<std::vector<std::byte>> rebuild_standard_container(
    std::span<const std::byte> container) noexcept;

// ---- Precompiled program tables (ReVIctory native.rs "FSSM" layout) ----------------
struct ConsoleRootLayoutEntry {
    std::uint32_t root_type{0};
    std::uint32_t table_offset_dwords{0};
    std::uint32_t user_sgprs{0};
    std::uint32_t base_register{0};
    std::uint8_t first_user_data_dword{0};
    std::uint8_t root_slot{0};
};

struct ConsoleUsedResource {
    std::uint8_t resource_type{0};  // 0 SRV, 1 sampler, 2 CBV, 3 UAV, else other
    std::uint8_t root_type{0};
    std::uint32_t table_offset_dwords{0};
    std::uint32_t lower_bound{0};
    std::uint32_t stride{0};
    std::uint8_t descriptor_dwords{0};
    std::uint8_t first_user_data_dword{0};
    std::uint8_t root_slot{0};
};

struct ConsoleProgramTables {
    std::string hw_stage{};  // LS HS ES GS VS PS MS CS
    bool wave64{false};
    std::uint64_t code_size{0};
    std::vector<ConsoleRootLayoutEntry> root_layout{};
    std::vector<ConsoleUsedResource> used_resources{};
};

// An XBCH blob that could not be decoded (corrupt, truncated, oversized, ...): never treated as
// absent. Each one is also counted in ConsolePrecompiledTables::packed_blobs_left_undecoded.
struct ConsolePackedBlobFailure {
    std::uint32_t offset{0};  // relative to the start of the DXIL part payload
    std::uint32_t size{0};
    std::string reason{};
};

struct ConsolePrecompiledTables {
    std::vector<ConsoleProgramTables> programs{};
    // XBCH blobs whose tables are NOT in `programs`: every packed blob when the build has no
    // inflate (PZ_HAS_ZLIB undefined) plus every packed blob that failed to decode.
    std::uint32_t packed_blobs_left_undecoded{0};
    std::uint32_t packed_blobs_decoded{0};                 // XBCH blobs whose tables are in `programs`
    std::vector<ConsolePackedBlobFailure> packed_blob_failures{};  // decode failures, with reasons
};

// True when this build can inflate XBCH blobs (zlib linked, PZ_HAS_ZLIB).
[[nodiscard]] bool console_shader_has_inflate() noexcept;

// Largest unpacked size an XBCH blob may declare or produce (16 MiB, as the reference).
inline constexpr std::uint64_t kConsoleMaxUnpackedBlobSize = 16ull << 20;

// Unwraps one XBCH blob (header "XBCH", u32 version 3, u64 packed size, u64 unpacked size, zlib
// stream) to the bytes it carries (an "FSSM" blob). Bounds-checked; refuses with a distinct error
// text a bad magic / version, an unpacked size above kConsoleMaxUnpackedBlobSize, a packed size
// beyond the blob, a truncated or corrupt zlib stream, output above or below the stated unpacked
// size, data after the end of the zlib stream and non-zero bytes after the stream inside the blob.
// Without zlib in the build it returns UnsupportedFeature.
[[nodiscard]] core::Result<std::vector<std::byte>> unpack_xbch_blob(
    std::span<const std::byte> xbch) noexcept;

// Decodes one unpacked "FSSM" blob (header "FSSM", version 0x101, payload size, payload).
[[nodiscard]] core::Result<std::vector<ConsoleProgramTables>> decode_fssm_blob(
    std::span<const std::byte> fssm) noexcept;

// Decodes the precompiled-program tables the container carries: unpacked ones (kind 0x0c) and,
// when the build has inflate, zlib-packed ones (kind 0x0d, via unpack_xbch_blob). A packed blob
// that cannot be decoded is recorded in packed_blob_failures and counted in
// packed_blobs_left_undecoded (it does not fail the whole call); without inflate packed blobs are
// only counted.
[[nodiscard]] core::Result<ConsolePrecompiledTables> decode_precompiled_tables(
    std::span<const std::byte> container,
    const ConsoleShaderDescription& description) noexcept;

// Compares used resources of the precompiled programs with the bindings the ingestor
// found in the bitcode. Differences are reported, never resolved. Matching is by class
// and register only (the used-resource record carries no register space).
[[nodiscard]] std::vector<std::string> compare_tables_with_bindings(
    const ConsolePrecompiledTables& tables,
    const DxilShaderMetadata& metadata);

// ---- Backend interface ---------------------------------------------------------------
enum class ConsoleBindingSource : std::uint8_t {
    BitcodeMetadata = 0,
};

struct ConsoleShaderResult {
    std::vector<std::byte> host_dxil{};
    DxilShaderMetadata metadata{};
    std::string backend_id{};
    std::uint32_t backend_version{0};
    ConsoleBindingSource binding_source{ConsoleBindingSource::BitcodeMetadata};
    ConsoleShaderDescription description{};
    std::vector<std::byte> compiler_options{};  // payload of the compiler-options addition, surfaced
    ConsolePrecompiledTables precompiled{};
    bool precompiled_tables_decoded{false};
    std::vector<std::string> binding_differences{};
    std::vector<std::string> notes{};
};

class ConsoleShaderBackend {
public:
    virtual ~ConsoleShaderBackend() = default;
    [[nodiscard]] virtual std::string_view name() const noexcept = 0;
    [[nodiscard]] virtual std::uint32_t version() const noexcept = 0;
    [[nodiscard]] virtual core::Result<ConsoleShaderResult> translate(
        std::span<const std::byte> console_container) noexcept = 0;
};

// First backend: the shader's own bitcode, unmodified, through ExternalDxilIngestor.
class BitcodePassthroughBackend final : public ConsoleShaderBackend {
public:
    [[nodiscard]] static core::Result<std::unique_ptr<BitcodePassthroughBackend>> create(
        const D3d12DeviceContext* device = nullptr) noexcept;

    [[nodiscard]] std::string_view name() const noexcept override;
    [[nodiscard]] std::uint32_t version() const noexcept override;
    [[nodiscard]] core::Result<ConsoleShaderResult> translate(
        std::span<const std::byte> console_container) noexcept override;

    // Text of the last "not eligible for the bitcode path" refusal (the ingestor's own
    // message, which core::Error cannot carry because its message is non-owning).
    [[nodiscard]] std::string last_refusal() const;

private:
    explicit BitcodePassthroughBackend(std::unique_ptr<ExternalDxilIngestor> ingestor) noexcept;

    std::unique_ptr<ExternalDxilIngestor> ingestor_;
    mutable std::mutex refusal_mutex_{};
    std::string last_refusal_{};
};

// Key of a translated console shader: hash of the whole console container, backend id,
// backend version (same 128-bit dual hash construction the pipeline cache uses).
[[nodiscard]] PipelineCacheKey console_shader_cache_key(
    std::span<const std::byte> console_container,
    std::string_view backend_id,
    std::uint32_t backend_version) noexcept;

}  // namespace pz::graphics
