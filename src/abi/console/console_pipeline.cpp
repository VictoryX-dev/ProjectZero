// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-063 / ADR-064: console root signatures, serialized blobs and pipeline states over host D3D12
// objects of the console device's host device.
//
// Layouts, slot order and the console model follow ReVIctory (https://github.com/ReTerryDavis/ReVIctory,
// GPL-3.0-or-later, commit 22c60db): crates/victory-gpu/src/root.rs (`Desc`, `VersionedDesc`,
// CONSOLE_FLAGS, `serialize`, `serialize_versioned`, `create`, ROOT_SIGNATURE_IIDS, FUNCTIONS),
// crates/victory-gpu/src/pipeline.rs (`GraphicsHead`, `ComputeHead`, `Pipeline` and its packet,
// `create_graphics`, `create_compute`, `StreamDesc`, `subobject` for the standard subobject types,
// `create_stream`, PIPELINE_IIDS, FUNCTIONS), crates/victory-gpu/src/device.rs (slots 0x50, 0x58, 0x80,
// 0x2b0) and crates/victory-hle/src/modules/d3d12x.rs (the serializer exports). Adapted to C++ for this
// runtime; no file of that project is copied.
//
// The model: root signature descriptions have the desktop layout and the host serializes them; the
// serialized form is the host's, which the host's CreateRootSignature reads (root.rs). Pipeline
// descriptions start as on PC - the root signature, then the shader stages (pipeline.rs) - and streams
// carry subobjects of the standard types in the desktop layouts. Each shader goes through path A
// (pz::graphics::BitcodePassthroughBackend: the shader's own DXIL bitcode to the host), never through a
// substitute.
//
// Where this differs from ReVIctory, and why:
//   - ReVIctory drops the console's root signature flags (bits 24-31) before serializing; their meaning
//     is not stated there. Dropping them could change what the root signature means, so here a
//     description or blob with any of them is refused and recorded.
//   - ReVIctory makes host pipelines at a pipeline's first draw, from its own shader translation, and
//     only for streams (the plain graphics description keeps its containers only). Here the host
//     pipeline is made at creation from path A's output, for the plain graphics and compute descriptions
//     (whose fields after the head are read in the desktop layout - unverified beyond the head against
//     a console title) and for streams.
//   - As ReVIctory's pipeline/host.rs `host_blend` does, blending is turned off on integer render targets
//     (the console does not blend them; the host refuses a pipeline that asks to): the same drawing, listed
//     with the pipeline's paths. ReVIctory's other host-side changes are not taken: console formats stood
//     in for by others (16-bit depth with stencil as 24-bit, R9G9B9E5 / 16-bit colour targets), the
//     console's rectangle and quad topologies drawn through a geometry stage, alpha to coverage switches.
//   - Left out (recorded): the console's own stream subobjects (types 23 and up: ReVIctory numbers
//     amplification / mesh shaders 23 / 24 and sizes the console types 25-29 from a console SDK
//     header), the extensions of CreateComputePipelineStateX (0x1f0; ignored in ReVIctory), the
//     root signature deserializer (a host interface in ReVIctory), a pipeline's cached blob (the host
//     compiles the pipeline; recorded when a title passes one) and GetCachedBlob.
//
// Path A policy for console additions (the owner's decision: what a shader's additions carry is
// honoured or the shader is refused): a plain DXIL container passes through. A container with console
// additions passes only if every addition is the program and bitcode, a precompiled program (the
// console's machine code for the same program, whose used resources are compared with the bitcode's
// bindings and must not differ) or the shader hash. A precompiled program may be packed (zlib, "XBCH")
// only if this build inflates it (console_shader_has_inflate()) and every packed blob of the container
// was decoded: a packed blob that failed to decode, one left undecoded (no inflate), tables that could
// not be compared and any binding difference refuse the shader with that reason - a packed program is
// never let through uncompared. Compiler options, undecoded tables and blobs, unindexed bytes and an
// ACCC part are refused with the kind named. Not verified against a real console shader.

#include "console_internal.hpp"

#include <cstdio>
#include <new>
#include <optional>
#include <span>

#include "pz/graphics/console_shader.hpp"

namespace pz::abi::console_gpu {

namespace detail {

namespace {

// ---- interface identifiers (public d3d12.h / d3dcommon.h values, as root.rs and pipeline.rs list them)

// ID3D12RootSignature, then ID3D12DeviceChild and ID3D12Object (root.rs ROOT_SIGNATURE_IIDS).
constexpr std::array<GUID, 3> kRootSignatureIids = {{
    {0xc54a6b66u, 0x72dfu, 0x4ee8u, {0x8bu, 0xe5u, 0xa9u, 0x46u, 0xa1u, 0x42u, 0x92u, 0x14u}},
    kPageableIids[1],
    kPageableIids[2],
}};
// ID3D12PipelineState, then the device child's (pipeline.rs PIPELINE_IIDS).
constexpr std::array<GUID, 4> kPipelineIids = {{
    {0x765a30f3u, 0xf624u, 0x4c6fu, {0xa8u, 0x28u, 0xacu, 0xe9u, 0x48u, 0x62u, 0x24u, 0x45u}},
    kPageableIids[0],
    kPageableIids[1],
    kPageableIids[2],
}};
// ID3DBlob (ID3D10Blob).
constexpr std::array<GUID, 1> kBlobIids = {{
    {0x8ba5fb08u, 0x5195u, 0x40e2u, {0xacu, 0x58u, 0x0du, 0x98u, 0x9cu, 0x3au, 0x01u, 0x02u}},
}};

constexpr std::size_t kRootSignatureSlots = 24u;  // root.rs: Table<24>
constexpr std::size_t kPipelineSlots = 24u;       // pipeline.rs: Table<24>

// root.rs CONSOLE_FLAGS: the console's own root signature flags.
constexpr std::uint32_t kConsoleRootFlags = 0xff000000u;
// Desktop D3D12_PIPELINE_STATE_FLAGS: tool debug, dynamic depth bias, dynamic index buffer strip cut.
constexpr std::uint32_t kDesktopPipelineFlags = 0x1u | 0x4u | 0x8u;

std::string text_of(const char* method, const std::string& what) {
    return std::string{"d3d12_xs "} + method + ": " + what;
}

// ---- the blob (root.rs: the console's blob has IUnknown, GetBufferPointer, GetBufferSize) ----------------

BlobObject* blob(void* self) noexcept {
    return static_cast<BlobObject*>(self);
}

HRESULT WINAPI blob_query_interface(void* self, const GUID* iid, void** out) noexcept {
    return answer(kBlob, iid, is_one_of(iid, kBlobIids) ? self : nullptr, out);
}

ULONG WINAPI blob_release(void* self) noexcept {
    const auto [left, last] = drop_ref(self);
    if (!last) {
        return left;
    }
    if (Impl* const im = active(); im != nullptr) {
        std::lock_guard lk{im->mu};
        if (im->blobs.erase(blob(self)) == 0u) {
            return 0u;
        }
    }
    delete blob(self);
    return 0u;
}

void* WINAPI blob_pointer(void* self) noexcept {
    return blob(self)->bytes.data();
}

SIZE_T WINAPI blob_size(void* self) noexcept {
    return blob(self)->bytes.size();
}

const std::array<Slot, 5> kBlobTable = {{
    slot(&blob_query_interface),
    slot(&add_ref),
    slot(&blob_release),
    slot(&blob_pointer),  // 0x18 GetBufferPointer
    slot(&blob_size),     // 0x20 GetBufferSize
}};

// A blob holding a copy of `host`'s bytes, with one reference; null if there is no room.
BlobObject* make_blob(Impl* im, ID3DBlob* host) noexcept {
    auto* b = new (std::nothrow) BlobObject{};
    if (b == nullptr) {
        return nullptr;
    }
    b->object.functions = kBlobTable.data();
    b->object.refs.store(1u, std::memory_order_relaxed);
    try {
        const auto* p = static_cast<const std::uint8_t*>(host->GetBufferPointer());
        b->bytes.assign(p, p + host->GetBufferSize());
        std::lock_guard lk{im->mu};
        im->blobs.insert(b);
    } catch (...) {
        delete b;
        return nullptr;
    }
    return b;
}

// The host serializer's answer to the guest: its blob or its error text as the console's blob object.
long hand_out_serialized(Impl* im, HRESULT hr, ID3DBlob* host_blob, ID3DBlob* host_error, void** out_blob,
                         void** out_error, const char* method) noexcept {
    if (FAILED(hr)) {
        std::string why;
        try {
            why = "the host refused the description (" + hex32(static_cast<std::uint32_t>(hr)) + ")";
            if (host_error != nullptr) {
                const auto* p = static_cast<const char*>(host_error->GetBufferPointer());
                std::string text{p, host_error->GetBufferSize()};
                while (!text.empty() && (text.back() == '\0' || text.back() == '\n' || text.back() == '\r')) {
                    text.pop_back();
                }
                why += ": " + text;
            }
            note(text_of(method, why));
        } catch (...) {
        }
        if (out_error != nullptr && host_error != nullptr) {
            *out_error = make_blob(im, host_error);
        }
        return hr;
    }
    if (host_blob == nullptr) {
        return E_UNEXPECTED;
    }
    BlobObject* const b = make_blob(im, host_blob);
    if (b == nullptr) {
        return E_OUTOFMEMORY;
    }
    *out_blob = b;
    return hr;
}

void refuse_console_root_flags(const char* method, std::uint32_t flags) noexcept {
    try {
        note(text_of(method, "console root signature flags " + hex32(flags & kConsoleRootFlags) +
                                 " not implemented (refused; their meaning is not known to this runtime)"));
    } catch (...) {
    }
}

// The root signature flags of a serialized root signature: a DXBC container's RTS0 part (version,
// parameter count and offset, static sampler count and offset, flags). Nothing if it is not one.
std::optional<std::uint32_t> serialized_root_flags(const std::uint8_t* p, std::size_t n) noexcept {
    const auto read = [&](std::size_t at) {
        std::uint32_t v = 0;
        std::memcpy(&v, p + at, sizeof(v));
        return v;
    };
    if (n < 32u || std::memcmp(p, "DXBC", 4) != 0) {
        return std::nullopt;
    }
    const std::uint32_t parts = read(28u);
    if (parts > (n - 32u) / 4u) {
        return std::nullopt;
    }
    for (std::uint32_t i = 0; i < parts; ++i) {
        const std::size_t at = read(32u + 4u * i);
        if (at > n || n - at < 8u || std::memcmp(p + at, "RTS0", 4) != 0) {
            continue;
        }
        const std::size_t size = read(at + 4u);
        if (size < 24u || size > n - at - 8u) {
            return std::nullopt;
        }
        return read(at + 8u + 20u);
    }
    return std::nullopt;
}

// ---- the root signature (root.rs) --------------------------------------------------------------------

RootSignatureObject* root(void* self) noexcept {
    return static_cast<RootSignatureObject*>(self);
}

HRESULT WINAPI root_query_interface(void* self, const GUID* iid, void** out) noexcept {
    return answer(kRootSignature, iid, is_one_of(iid, kRootSignatureIids) ? self : nullptr, out);
}

// object.rs `release_boxed`. Commands recorded and not yet run keep the host root signature
// (AllocatorObject::held).
ULONG WINAPI root_release(void* self) noexcept {
    const auto [left, last] = drop_ref(self);
    if (!last) {
        return left;
    }
    if (Impl* const im = active(); im != nullptr) {
        std::lock_guard lk{im->mu};
        if (im->root_signatures.erase(root(self)) == 0u) {
            return 0u;
        }
        erase_private_data_locked(im, self);
    }
    root(self)->host->Release();
    delete root(self);
    return 0u;
}

// root.rs FUNCTIONS: IUnknown 3, object 4, device child 1.
const std::array<Slot, kRootSignatureSlots> kRootSignatureTable = [] {
    auto f = d3d12_object_table<kRootSignature>(std::make_index_sequence<kRootSignatureSlots>{});
    f[0] = slot(&root_query_interface);
    f[2] = slot(&root_release);
    f[7] = slot(&child_get_device);  // 0x38 GetDevice
    return f;
}();

// ---- the pipeline state (pipeline.rs) --------------------------------------------------------------------

PipelineObject* pipeline(void* self) noexcept {
    return static_cast<PipelineObject*>(self);
}

HRESULT WINAPI pipeline_query_interface(void* self, const GUID* iid, void** out) noexcept {
    return answer(kPipeline, iid, is_one_of(iid, kPipelineIids) ? self : nullptr, out);
}

ULONG WINAPI pipeline_release(void* self) noexcept {
    const auto [left, last] = drop_ref(self);
    if (!last) {
        return left;
    }
    if (Impl* const im = active(); im != nullptr) {
        std::lock_guard lk{im->mu};
        if (im->pipelines.erase(pipeline(self)) == 0u) {
            return 0u;
        }
        erase_private_data_locked(im, self);
    }
    pipeline(self)->host->Release();
    delete pipeline(self);
    return 0u;
}

// pipeline.rs FUNCTIONS: IUnknown 3, object 4, device child 1, pipeline 3 (GetCachedBlob, 0x40, left out).
const std::array<Slot, kPipelineSlots> kPipelineTable = [] {
    auto f = d3d12_object_table<kPipeline>(std::make_index_sequence<kPipelineSlots>{});
    f[0] = slot(&pipeline_query_interface);
    f[2] = slot(&pipeline_release);
    f[7] = slot(&child_get_device);  // 0x38 GetDevice
    return f;
}();

// ---- building a host pipeline ------------------------------------------------------------------------------

// One pipeline creation: its number, the shader containers path A made (kept until the host pipeline is
// made), the path records, and why it was refused.
struct Build {
    Impl* im;
    const char* method;
    std::uint32_t serial;
    std::vector<std::vector<std::byte>> code;
    std::vector<std::string> paths;
    std::string why;
    std::uint32_t plain{0};
    std::uint32_t additions{0};
    std::uint32_t refused{0};
};

const char* addition_name(graphics::ConsoleAdditionKind k) noexcept {
    using K = graphics::ConsoleAdditionKind;
    switch (k) {
    case K::ProgramAndBitcode: return "program and bitcode";
    case K::CompilerOptions: return "compiler options";
    case K::PrecompiledRaw: return "precompiled program";
    case K::PrecompiledPacked: return "packed precompiled program";
    case K::Table0e: return "undecoded table";
    case K::ShaderHash: return "shader hash";
    case K::Blob12: return "undecoded blob";
    case K::Unindexed: return "bytes no index entry covers";
    case K::Unknown: return "unknown kind";
    }
    return "unknown kind";
}

void delete_backend(graphics::BitcodePassthroughBackend* p) {
    delete p;
}

// Path A, made on the first pipeline. Caller holds shader_mu.
graphics::BitcodePassthroughBackend* backend_locked(Impl* im) {
    if (!im->backend_tried) {
        im->backend_tried = true;
        auto made = graphics::BitcodePassthroughBackend::create(nullptr);
        if (made.has_value()) {
            im->backend = decltype(im->backend){made->release(), &delete_backend};
        } else {
            im->backend_failure = std::string{made.error().message};
        }
    }
    return im->backend.get();
}

// The shader container `in` through path A into `out`; false with `why` set if path A refuses it.
bool path_a(Impl* im, std::span<const std::byte> in, std::vector<std::byte>& out, bool& with_additions,
            std::string& detail, std::string& why) {
    using K = graphics::ConsoleAdditionKind;
    const auto described = graphics::read_console_shader(in);
    if (!described.has_value()) {
        why = "not a readable shader container (" + std::string{described.error().message} + ")";
        return false;
    }
    const graphics::ConsoleShaderDescription& d = *described;
    with_additions = d.console_layout || d.has_xdat_index || !d.additions.empty() || d.has_accc_part;
    if (d.has_accc_part) {
        why = "the container has an ACCC part (native code of another compiler), which this runtime does not honour";
        return false;
    }
    if (d.has_compiler_options) {
        why = "console addition: compiler options, which this runtime does not interpret";
        return false;
    }
    std::string kinds;
    std::uint32_t packed = 0;
    for (const graphics::ConsoleAddition& a : d.additions) {
        char kind[16]{};
        (void)std::snprintf(kind, sizeof(kind), "0x%02X", static_cast<unsigned>(a.raw_kind));
        if (a.kind == K::PrecompiledPacked) {
            if (!graphics::console_shader_has_inflate()) {
                why = std::string{"console addition kind "} + kind +
                      " (packed precompiled program): this build cannot inflate it, so its tables cannot be compared "
                      "with the bitcode's bindings";
                return false;
            }
            ++packed;
        } else if (a.kind != K::ProgramAndBitcode && a.kind != K::PrecompiledRaw && a.kind != K::ShaderHash) {
            why = std::string{"console addition kind "} + kind + " (" + addition_name(a.kind) +
                  "), whose content this runtime does not honour";
            return false;
        }
        kinds += kinds.empty() ? kind : std::string{", "} + kind;
    }
    std::lock_guard sk{im->shader_mu};
    graphics::BitcodePassthroughBackend* const backend = backend_locked(im);
    if (backend == nullptr) {
        why = "path A is not available (" + im->backend_failure + ")";
        return false;
    }
    auto r = backend->translate(in);
    if (!r.has_value()) {
        why = std::string{r.error().message};
        if (const std::string refusal = backend->last_refusal(); !refusal.empty()) {
            why += ": " + refusal;
        }
        return false;
    }
    // Packed precompiled programs: every one decoded, none failed, none left over - in that order, so the
    // most specific reason is the one recorded.
    if (!r->precompiled.packed_blob_failures.empty()) {
        const graphics::ConsolePackedBlobFailure& f = r->precompiled.packed_blob_failures.front();
        why = "a packed precompiled program (at DXIL payload offset " + hex32(f.offset) + ", " + std::to_string(f.size) +
              " bytes) could not be decoded: " + f.reason;
        return false;
    }
    if (r->precompiled.packed_blobs_left_undecoded != 0u) {
        why = std::to_string(r->precompiled.packed_blobs_left_undecoded) +
              " packed precompiled program(s) left undecoded, so their tables cannot be compared with the bitcode's "
              "bindings";
        return false;
    }
    if (r->precompiled.packed_blobs_decoded != packed) {
        why = std::to_string(packed) + " packed precompiled program(s) in the container but " +
              std::to_string(r->precompiled.packed_blobs_decoded) + " decoded";
        return false;
    }
    if (!r->binding_differences.empty()) {
        why = "the precompiled program's resources differ from the bitcode's bindings (" + r->binding_differences.front() + ")";
        return false;
    }
    if ((d.has_precompiled_programs || packed != 0u) && !r->precompiled_tables_decoded) {
        why = "the precompiled program tables could not be compared with the bitcode's bindings";
        return false;
    }
    out = std::move(r->host_dxil);
    char version[16]{};
    (void)std::snprintf(version, sizeof(version), " %u", static_cast<unsigned>(backend->version()));
    const std::string by = "(" + std::string{backend->name()} + version + ")";
    detail = with_additions ? "path A, console additions removed and listed (" + kinds +
                                  "), the shader's own bitcode passed to the host " + by
                            : "path A, plain DXIL container passed to the host unchanged " + by;
    return true;
}

// Replaces the stage's container with path A's; an empty stage stays empty. False: refused (b.why).
bool stage(Build& b, const char* name, D3D12_SHADER_BYTECODE& code) {
    if (code.pShaderBytecode == nullptr || code.BytecodeLength == 0u) {
        code = {};
        return true;
    }
    const std::span<const std::byte> in{static_cast<const std::byte*>(code.pShaderBytecode), code.BytecodeLength};
    std::vector<std::byte> out;
    bool with_additions = false;
    std::string detail;
    std::string why;
    const std::string head = "pipeline " + std::to_string(b.serial) + " (" + b.method + ") " + name + " shader: ";
    if (!path_a(b.im, in, out, with_additions, detail, why)) {
        ++b.refused;
        b.paths.push_back(head + "refused - " + why);
        b.why = std::string{name} + " shader refused by path A: " + why;
        return false;
    }
    ++(with_additions ? b.additions : b.plain);
    b.paths.push_back(head + detail);
    b.code.push_back(std::move(out));
    code.pShaderBytecode = b.code.back().data();
    code.BytecodeLength = b.code.back().size();
    return true;
}

bool format_ok(Build& b, const char* what, std::uint32_t format) {
    if (desktop_format(format)) {
        return true;
    }
    b.why = std::string{what} + " format " + std::to_string(format) + " is a console format, not implemented";
    return false;
}

bool input_layout_ok(Build& b, const D3D12_INPUT_LAYOUT_DESC& layout) {
    if (layout.NumElements != 0u && layout.pInputElementDescs == nullptr) {
        b.why = "an input layout without elements";
        return false;
    }
    for (UINT i = 0; i < layout.NumElements; ++i) {
        if (!format_ok(b, "an input element's", layout.pInputElementDescs[i].Format)) {
            return false;
        }
    }
    return true;
}

bool targets_ok(Build& b, UINT count, const DXGI_FORMAT* formats) {
    if (count > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT) {
        b.why = "more than eight render targets";
        return false;
    }
    for (UINT i = 0; i < count; ++i) {
        if (!format_ok(b, "a render target", formats[i])) {
            return false;
        }
    }
    return true;
}

bool common_ok(Build& b, UINT nodes, std::uint32_t flags) {
    if (nodes > 1u) {
        b.why = "node mask " + hex32(nodes) + " (the device has one node)";
        return false;
    }
    if ((flags & ~kDesktopPipelineFlags) != 0u) {
        b.why = "pipeline flags " + hex32(flags & ~kDesktopPipelineFlags) + " not implemented";
        return false;
    }
    return true;
}

// The integer colour formats (DXGI's *_UINT / *_SINT render target formats), which do not blend.
bool integer_target(DXGI_FORMAT f) noexcept {
    switch (f) {
    case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32A32_SINT:
    case DXGI_FORMAT_R32G32B32_UINT: case DXGI_FORMAT_R32G32B32_SINT:
    case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R8G8B8A8_UINT: case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_R16G16_UINT: case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R8G8_UINT: case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_R8_UINT: case DXGI_FORMAT_R8_SINT:
        return true;
    default:
        return false;
    }
}

// pipeline/host.rs `host_blend`: the console's colour block does not blend into an integer render target (its
// surface bypasses blending for integer formats), so titles leave blending on there; the host refuses such a
// pipeline (E_INVALIDARG). Blending off on exactly those targets is what the console draws; every other
// target keeps the title's state (one description for all becomes one copy per target). Logic operations are
// left as they are. Each target changed is listed with the pipeline's paths.
void integer_targets_unblended(Build& b, D3D12_BLEND_DESC& blend, UINT count, const DXGI_FORMAT* formats) {
    count = count < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT ? count : D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT;
    const bool per_target = blend.IndependentBlendEnable != FALSE;
    const auto blends = [&](UINT i) { return blend.RenderTarget[per_target ? i : 0u].BlendEnable != FALSE; };
    bool any = false;
    for (UINT i = 0; i < count; ++i) {
        any = any || (integer_target(formats[i]) && blends(i));
    }
    if (!any) {
        return;
    }
    if (!per_target) {
        blend.IndependentBlendEnable = TRUE;
        for (UINT i = 1; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
            blend.RenderTarget[i] = blend.RenderTarget[0];
        }
    }
    for (UINT i = 0; i < count; ++i) {
        if (integer_target(formats[i]) && blend.RenderTarget[i].BlendEnable != FALSE) {
            blend.RenderTarget[i].BlendEnable = FALSE;
            b.paths.push_back("pipeline " + std::to_string(b.serial) + " (" + b.method + ") render target " +
                              std::to_string(i) + ": integer format " + std::to_string(static_cast<unsigned>(formats[i])) +
                              ", blending off (the console does not blend integer targets)");
        }
    }
}

// The cached blob a title passes is the console's; the host compiles the pipeline instead (recorded).
void drop_cached(Build& b, D3D12_CACHED_PIPELINE_STATE& cached) {
    if (cached.pCachedBlob != nullptr && cached.CachedBlobSizeInBytes != 0u) {
        note(text_of(b.method, "a cached pipeline blob is not used (the host compiles the pipeline)"));
    }
    cached = {};
}

// The host root signature of the guest's root signature `r` (referenced), null for null; false if `r`
// is not a live root signature.
bool host_root(Build& b, void* r, ComPtr<ID3D12RootSignature>& out) {
    out.Reset();
    if (r == nullptr) {
        return true;
    }
    std::lock_guard lk{b.im->mu};
    RootSignatureObject* const live = live_root_signature_locked(b.im, r);
    if (live == nullptr) {
        b.why = "an object that is not a live root signature";
        return false;
    }
    out = live->host;
    return true;
}

// A new pipeline creation's number.
Build start(Impl* im, const char* method) {
    Build b{im, method, 0u, {}, {}, {}};
    std::lock_guard lk{im->mu};
    b.serial = ++im->pipeline_serial;
    return b;
}

// Records the creation (paths, counts, refusal) and hands the pipeline out, or refuses it.
HRESULT finish(Build& b, HRESULT hr, ComPtr<ID3D12PipelineState> host, bool compute, const GUID* iid, void** out) {
    Impl* const im = b.im;
    std::string refusal;
    if (SUCCEEDED(hr) && host == nullptr) {
        hr = E_UNEXPECTED;
    }
    if (FAILED(hr) && b.why.empty()) {
        b.why = "the host refused the pipeline (" + hex32(static_cast<std::uint32_t>(hr)) + ")";
    }
    if (FAILED(hr)) {
        refusal = text_of(b.method, "pipeline " + std::to_string(b.serial) + " refused: " + b.why);
    }
    PipelineObject* p = nullptr;
    if (SUCCEEDED(hr) && out != nullptr) {
        p = new (std::nothrow) PipelineObject{};
        if (p == nullptr) {
            hr = E_OUTOFMEMORY;
        } else {
            p->object.functions = kPipelineTable.data();
            p->host = host.Detach();
            p->serial = b.serial;
            p->compute = compute;
        }
    }
    {
        std::lock_guard lk{im->mu};
        for (std::string& line : b.paths) {
            if (im->shader_paths.size() < ConsoleGraphics::kMaxRecordedGaps) {
                im->shader_paths.push_back(std::move(line));
            }
        }
        im->stats.shaders_plain += b.plain;
        im->stats.shaders_with_additions += b.additions;
        im->stats.shaders_refused += b.refused;
        if (FAILED(hr)) {
            ++im->stats.pipeline_create_refused;
        } else {
            ++im->stats.pipelines_created;
            if (p != nullptr) {
                im->pipelines.insert(p);
            }
        }
    }
    if (!refusal.empty()) {
        note(refusal);
    }
    if (FAILED(hr)) {
        if (out != nullptr) {
            *out = nullptr;
        }
        return hr;
    }
    if (out == nullptr) {
        return S_FALSE;  // asked only whether creation would succeed; it was made and let go
    }
    return answer(kPipeline, iid, p, out);
}

// pipeline.rs `subobject` for the standard types (the desktop D3D12_PIPELINE_STATE_SUBOBJECT_TYPE
// numbers through VIEW_INSTANCING, each subobject padded to 8 bytes): its size, type included.
std::size_t subobject_size(std::uint32_t kind) noexcept {
    switch (kind) {
    case 0: return 16u;                                         // root signature
    case 1: case 2: case 3: case 4: case 5: case 6: return 24u;  // VS PS DS HS GS CS
    case 7: return 40u;                                         // stream output
    case 8: return 336u;                                        // blend
    case 9: case 13: case 14: case 16: case 18: case 20: return 8u;
    case 10: return 48u;   // rasterizer
    case 11: return 56u;   // depth stencil
    case 12: return 24u;   // input layout
    case 15: return 40u;   // render target formats
    case 17: return 16u;   // sample description
    case 19: return 24u;   // cached pipeline
    case 21: return 64u;   // depth stencil 1
    case 22: return 32u;   // view instancing
    default: return 0u;
    }
}

constexpr std::array<const char*, 7> kStreamStages = {"", "vertex", "pixel", "domain", "hull", "geometry", "compute"};

}  // namespace

// ---- what recorded commands need (console_internal.hpp) ----------------------------------------------

RootSignatureObject* live_root_signature_locked(Impl* im, const void* p) noexcept {
    auto* const r = static_cast<RootSignatureObject*>(const_cast<void*>(p));
    return p != nullptr && im->root_signatures.contains(r) ? r : nullptr;
}

PipelineObject* live_pipeline_locked(Impl* im, const void* p) noexcept {
    auto* const r = static_cast<PipelineObject*>(const_cast<void*>(p));
    return p != nullptr && im->pipelines.contains(r) ? r : nullptr;
}

void free_pipeline_objects(Impl* im) noexcept {
    for (PipelineObject* p : im->pipelines) {
        p->host->Release();
        delete p;
    }
    im->pipelines.clear();
    for (RootSignatureObject* r : im->root_signatures) {
        r->host->Release();
        delete r;
    }
    im->root_signatures.clear();
    for (BlobObject* b : im->blobs) {
        delete b;
    }
    im->blobs.clear();
    im->backend.reset();
}

// ---- device slots (device.rs FUNCTIONS) ----------------------------------------------------------------

// 0x80 CreateRootSignature(node mask, blob, size, iid, out) - root.rs `create`: the host root signature
// of the serialized form.
HRESULT WINAPI device_create_root_signature(void* /*self*/, UINT nodes, const void* data, SIZE_T size, const GUID* iid,
                                            void** out) noexcept {
    constexpr const char* kMethod = "device CreateRootSignature";
    if (data == nullptr || size == 0u) {
        return E_INVALIDARG;
    }
    if (!is_one_of(iid, kRootSignatureIids)) {
        return answer(kRootSignature, iid, nullptr, out);
    }
    if (out != nullptr) {
        *out = nullptr;
    }
    Impl* const im = active();
    if (im == nullptr || im->host == nullptr) {
        return E_UNEXPECTED;
    }
    if (nodes > 1u) {
        note(text_of(kMethod, "node mask " + hex32(nodes) + " (the device has one node)"));
        return E_INVALIDARG;
    }
    if (const auto flags = serialized_root_flags(static_cast<const std::uint8_t*>(data), size);
        flags.has_value() && (*flags & kConsoleRootFlags) != 0u) {
        refuse_console_root_flags(kMethod, *flags);
        return E_NOTIMPL;
    }
    ComPtr<ID3D12RootSignature> host;
    if (const HRESULT hr = im->host->CreateRootSignature(0u, data, size, IID_PPV_ARGS(&host)); FAILED(hr)) {
        try {
            note(text_of(kMethod, "the host refused the root signature (" + hex32(static_cast<std::uint32_t>(hr)) + ")"));
        } catch (...) {
        }
        return hr;
    }
    if (out == nullptr) {
        return S_FALSE;  // asked only whether creation would succeed
    }
    auto* r = new (std::nothrow) RootSignatureObject{};
    if (r == nullptr) {
        return E_OUTOFMEMORY;
    }
    r->object.functions = kRootSignatureTable.data();
    r->host = host.Detach();
    try {
        std::lock_guard lk{im->mu};
        im->root_signatures.insert(r);
        ++im->stats.root_signatures_created;
    } catch (...) {
        r->host->Release();
        delete r;
        return E_OUTOFMEMORY;
    }
    return answer(kRootSignature, iid, r, out);
}

// 0x50 CreateGraphicsPipelineState(desc, iid, out) - pipeline.rs `create_graphics`: the root signature
// and the five stages (vertex, pixel, domain, hull, geometry) as on PC; the rest read in the desktop
// layout.
HRESULT WINAPI device_create_graphics_pipeline(void* /*self*/, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc,
                                               const GUID* iid, void** out) noexcept {
    if (desc == nullptr) {
        return E_INVALIDARG;
    }
    if (!is_one_of(iid, kPipelineIids)) {
        return answer(kPipeline, iid, nullptr, out);
    }
    Impl* const im = active();
    if (im == nullptr || im->host == nullptr) {
        return E_UNEXPECTED;
    }
    try {
        Build b = start(im, "CreateGraphicsPipelineState");
        D3D12_GRAPHICS_PIPELINE_STATE_DESC host = *desc;
        ComPtr<ID3D12RootSignature> root_host;
        const bool ok = host_root(b, desc->pRootSignature, root_host) && stage(b, "vertex", host.VS) &&
                        stage(b, "pixel", host.PS) && stage(b, "domain", host.DS) && stage(b, "hull", host.HS) &&
                        stage(b, "geometry", host.GS) && input_layout_ok(b, host.InputLayout) &&
                        targets_ok(b, host.NumRenderTargets, host.RTVFormats) &&
                        format_ok(b, "the depth", host.DSVFormat) &&
                        common_ok(b, host.NodeMask, static_cast<std::uint32_t>(host.Flags));
        if (!ok) {
            return finish(b, E_INVALIDARG, nullptr, false, iid, out);
        }
        host.pRootSignature = root_host.Get();
        host.NodeMask = 0u;
        drop_cached(b, host.CachedPSO);
        integer_targets_unblended(b, host.BlendState, host.NumRenderTargets, host.RTVFormats);
        ComPtr<ID3D12PipelineState> made;
        const HRESULT hr = im->host->CreateGraphicsPipelineState(&host, IID_PPV_ARGS(&made));
        return finish(b, hr, std::move(made), false, iid, out);
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

// 0x58 CreateComputePipelineState(desc, iid, out) - pipeline.rs `create_compute`: the root signature and
// the compute stage as on PC; the rest read in the desktop layout.
HRESULT WINAPI device_create_compute_pipeline(void* /*self*/, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc,
                                              const GUID* iid, void** out) noexcept {
    if (desc == nullptr) {
        return E_INVALIDARG;
    }
    if (!is_one_of(iid, kPipelineIids)) {
        return answer(kPipeline, iid, nullptr, out);
    }
    Impl* const im = active();
    if (im == nullptr || im->host == nullptr) {
        return E_UNEXPECTED;
    }
    try {
        Build b = start(im, "CreateComputePipelineState");
        D3D12_COMPUTE_PIPELINE_STATE_DESC host = *desc;
        ComPtr<ID3D12RootSignature> root_host;
        const bool ok = host_root(b, desc->pRootSignature, root_host) && stage(b, "compute", host.CS) &&
                        common_ok(b, host.NodeMask, static_cast<std::uint32_t>(host.Flags));
        if (!ok) {
            return finish(b, E_INVALIDARG, nullptr, true, iid, out);
        }
        host.pRootSignature = root_host.Get();
        host.NodeMask = 0u;
        drop_cached(b, host.CachedPSO);
        ComPtr<ID3D12PipelineState> made;
        const HRESULT hr = im->host->CreateComputePipelineState(&host, IID_PPV_ARGS(&made));
        return finish(b, hr, std::move(made), true, iid, out);
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

// 0x1f0 CreateComputePipelineStateX(desc, extension count, extensions, iid, out) - pipeline.rs
// `create_compute_x`: the plain compute description and console extensions (console shader settings).
// ReVIctory ignores the extensions; what they set is not known here, so a description with any is refused
// and recorded (E_NOTIMPL, no object), and one without is the plain creation (0x58).
HRESULT WINAPI device_create_compute_pipeline_x(void* self, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, UINT count,
                                                const void* extensions, const GUID* iid, void** out) noexcept {
    if (desc == nullptr) {
        return E_INVALIDARG;
    }
    if (count == 0u) {
        return device_create_compute_pipeline(self, desc, iid, out);
    }
    (void)extensions;
    if (out != nullptr) {
        *out = nullptr;
    }
    try {
        note("d3d12_xs device CreateComputePipelineStateX (0x1f0): console shader extensions are not implemented "
             "(their settings are not known here; not made)");
    } catch (...) {
    }
    if (Impl* const im = active(); im != nullptr) {
        std::lock_guard lk{im->mu};
        ++im->stats.pipeline_create_refused;
    }
    return E_NOTIMPL;
}

// 0x2b0 CreatePipelineState(stream desc, iid, out) - pipeline.rs `create_stream`: the stream's size and
// its subobjects, each a type then its data, padded to 8 bytes. A copy of the stream goes to the host's
// ID3D12Device2::CreatePipelineState with the root signature and shaders made the host's.
HRESULT WINAPI device_create_pipeline_stream(void* /*self*/, const D3D12_PIPELINE_STATE_STREAM_DESC* desc,
                                             const GUID* iid, void** out) noexcept {
    if (desc == nullptr || desc->pPipelineStateSubobjectStream == nullptr || desc->SizeInBytes == 0u) {
        return E_INVALIDARG;
    }
    if (!is_one_of(iid, kPipelineIids)) {
        return answer(kPipeline, iid, nullptr, out);
    }
    Impl* const im = active();
    if (im == nullptr || im->host == nullptr) {
        return E_UNEXPECTED;
    }
    try {
        Build b = start(im, "CreatePipelineState");
        ComPtr<ID3D12Device2> device2;
        if (FAILED(im->host.As(&device2))) {
            b.why = "the host device has no pipeline state streams (ID3D12Device2)";
            return finish(b, E_NOTIMPL, nullptr, false, iid, out);
        }
        const std::size_t size = desc->SizeInBytes;
        std::vector<std::uint64_t> words((size + 7u) / 8u);
        auto* const bytes = reinterpret_cast<std::uint8_t*>(words.data());
        std::memcpy(bytes, desc->pPipelineStateSubobjectStream, size);
        ComPtr<ID3D12RootSignature> root_host;
        bool compute = false;
        bool ok = true;
        std::size_t at = 0;
        std::uint8_t* blend_at = nullptr;    // the blend subobject's description (type 8)
        std::uint8_t* targets_at = nullptr;  // the render target formats' (type 15)
        while (ok && at + 8u <= size) {
            std::uint32_t kind = 0;
            std::memcpy(&kind, bytes + at, sizeof(kind));
            const std::size_t length = subobject_size(kind);
            if (length == 0u) {
                b.why = "pipeline subobject type " + std::to_string(kind) +
                        " not implemented (the console's own types are known only from a console SDK header)";
                ok = false;
                break;
            }
            if (length > size - at) {
                b.why = "a pipeline subobject past the end of the stream";
                ok = false;
                break;
            }
            std::uint8_t* const data = bytes + at;
            switch (kind) {
            case 0: {
                void* r = nullptr;
                std::memcpy(&r, data + 8, sizeof(r));
                ok = host_root(b, r, root_host);
                ID3D12RootSignature* const h = root_host.Get();
                std::memcpy(data + 8, &h, sizeof(h));
                break;
            }
            case 1: case 2: case 3: case 4: case 5: case 6: {
                auto* const code = reinterpret_cast<D3D12_SHADER_BYTECODE*>(data + 8);
                ok = stage(b, kStreamStages[kind], *code);
                compute = compute || kind == 6u;
                break;
            }
            case 8:
                blend_at = data + 4;
                break;
            case 12:
                ok = input_layout_ok(b, *reinterpret_cast<const D3D12_INPUT_LAYOUT_DESC*>(data + 8));
                break;
            case 15: {
                const auto* const f = reinterpret_cast<const D3D12_RT_FORMAT_ARRAY*>(data + 4);
                ok = targets_ok(b, f->NumRenderTargets, f->RTFormats);
                targets_at = data + 4;
                break;
            }
            case 16: {
                std::uint32_t format = 0;
                std::memcpy(&format, data + 4, sizeof(format));
                ok = format_ok(b, "the depth", format);
                break;
            }
            case 18: {
                std::uint32_t nodes = 0;
                std::memcpy(&nodes, data + 4, sizeof(nodes));
                ok = common_ok(b, nodes, 0u);
                const std::uint32_t one = 0u;
                std::memcpy(data + 4, &one, sizeof(one));
                break;
            }
            case 19:
                drop_cached(b, *reinterpret_cast<D3D12_CACHED_PIPELINE_STATE*>(data + 8));
                break;
            case 20: {
                std::uint32_t flags = 0;
                std::memcpy(&flags, data + 4, sizeof(flags));
                ok = common_ok(b, 0u, flags);
                break;
            }
            default:
                break;  // the desktop layout, as it is
            }
            at += length;
        }
        if (!ok) {
            return finish(b, E_INVALIDARG, nullptr, compute, iid, out);
        }
        if (blend_at != nullptr && targets_at != nullptr) {
            D3D12_BLEND_DESC blend{};
            D3D12_RT_FORMAT_ARRAY targets{};
            std::memcpy(&blend, blend_at, sizeof(blend));
            std::memcpy(&targets, targets_at, sizeof(targets));
            integer_targets_unblended(b, blend, targets.NumRenderTargets, targets.RTFormats);
            std::memcpy(blend_at, &blend, sizeof(blend));
        }
        const D3D12_PIPELINE_STATE_STREAM_DESC host{size, bytes};
        ComPtr<ID3D12PipelineState> made;
        const HRESULT hr = device2->CreatePipelineState(&host, IID_PPV_ARGS(&made));
        return finish(b, hr, std::move(made), compute, iid, out);
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

}  // namespace detail

// ---- d3d12_xs exports (root.rs `serialize`, `serialize_versioned`, `create_deserializer`) -------------

using namespace detail;

long serialize_root_signature(const void* desc, unsigned version, void** out_blob, void** out_error) noexcept {
    constexpr const char* kMethod = "D3D12SerializeRootSignature";
    if (out_error != nullptr) {
        *out_error = nullptr;
    }
    if (desc == nullptr || out_blob == nullptr) {
        return E_INVALIDARG;
    }
    *out_blob = nullptr;
    Impl* const im = active();
    if (im == nullptr) {
        return E_UNEXPECTED;
    }
    D3D12_ROOT_SIGNATURE_DESC d{};
    std::memcpy(&d, desc, sizeof(d));
    if ((static_cast<std::uint32_t>(d.Flags) & kConsoleRootFlags) != 0u) {
        refuse_console_root_flags(kMethod, static_cast<std::uint32_t>(d.Flags));
        return E_NOTIMPL;
    }
    ComPtr<ID3DBlob> blob;
    ComPtr<ID3DBlob> error;
    const HRESULT hr =
        D3D12SerializeRootSignature(&d, static_cast<D3D_ROOT_SIGNATURE_VERSION>(version), &blob, &error);
    return hand_out_serialized(im, hr, blob.Get(), error.Get(), out_blob, out_error, kMethod);
}

long serialize_versioned_root_signature(const void* desc, void** out_blob, void** out_error) noexcept {
    constexpr const char* kMethod = "D3D12SerializeVersionedRootSignature";
    if (out_error != nullptr) {
        *out_error = nullptr;
    }
    if (desc == nullptr || out_blob == nullptr) {
        return E_INVALIDARG;
    }
    *out_blob = nullptr;
    Impl* const im = active();
    if (im == nullptr) {
        return E_UNEXPECTED;
    }
    // root.rs `VersionedDesc`: every version's description starts with the 1.0 fields (the flags at the
    // same place).
    const auto* d = static_cast<const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*>(desc);
    const auto flags = static_cast<std::uint32_t>(d->Desc_1_0.Flags);
    if ((flags & kConsoleRootFlags) != 0u) {
        refuse_console_root_flags(kMethod, flags);
        return E_NOTIMPL;
    }
    ComPtr<ID3DBlob> blob;
    ComPtr<ID3DBlob> error;
    const HRESULT hr = D3D12SerializeVersionedRootSignature(d, &blob, &error);
    return hand_out_serialized(im, hr, blob.Get(), error.Get(), out_blob, out_error, kMethod);
}

long create_root_signature_deserializer(const void* /*blob*/, std::size_t /*size*/, const void* /*iid*/,
                                        void** out) noexcept {
    if (out != nullptr) {
        *out = nullptr;
    }
    if (Impl* const im = active(); im != nullptr) {
        im->note("d3d12_xs D3D12CreateRootSignatureDeserializer: not implemented");
    }
    return E_NOTIMPL;
}

}  // namespace pz::abi::console_gpu
