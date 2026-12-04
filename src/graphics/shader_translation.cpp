// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/graphics/shader_translation.hpp"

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
#include <dxcapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "pz/core/compatibility_diagnostics.hpp"
#include "pz/core/time.hpp"

namespace pz::graphics {

namespace {

using Microsoft::WRL::ComPtr;

[[nodiscard]] std::uint64_t fnv1a64(std::span<const std::byte> data) noexcept {
    std::uint64_t h = 14695981039346656037ULL;
    for (const std::byte b : data) {
        h ^= static_cast<std::uint64_t>(b);
        h *= 1099511628211ULL;
    }
    return h;
}

struct Hash128 {
    std::uint64_t lo{14695981039346656037ULL};
    std::uint64_t hi{0x9E37'79B9'7F4A'7C15ULL};

    void feed(const void* data, std::size_t len) noexcept {
        const auto* p = static_cast<const std::uint8_t*>(data);
        for (std::size_t i = 0; i < len; ++i) {
            lo ^= static_cast<std::uint64_t>(p[i]);
            lo *= 1099511628211ULL;
            hi ^= static_cast<std::uint64_t>(p[i]) + 0x9E37'79B9'7F4A'7C15ULL + (hi << 6u) + (hi >> 2u);
            hi *= 0xBF58'476D'1CE4'E5B9ULL;
        }
    }

    template <typename T>
    void feed_pod(const T& v) noexcept {
        feed(&v, sizeof(T));
    }
};

struct IrCacheKey {
    std::uint64_t lo{0};
    std::uint64_t hi{0};
    [[nodiscard]] constexpr bool operator==(const IrCacheKey&) const noexcept = default;
};

struct IrCacheKeyHash {
    [[nodiscard]] std::size_t operator()(const IrCacheKey& k) const noexcept {
        return static_cast<std::size_t>(k.lo ^ (k.hi * 0x9E37'79B9'7F4A'7C15ULL));
    }
};

struct PzshBinaryHeader {
    char magic[4]{'P', 'Z', 'S', 'H'};
    std::uint32_t version{kPzshFormatVersion};
    std::uint32_t stage{0};
    std::uint32_t num_temps{0};
    std::uint32_t threads_x{1};
    std::uint32_t threads_y{1};
    std::uint32_t threads_z{1};
    std::uint32_t entry_len{0};
    std::uint32_t num_inputs{0};
    std::uint32_t num_outputs{0};
    std::uint32_t num_resources{0};
    std::uint32_t num_instructions{0};
    std::uint64_t payload_bytes{0};
    std::uint64_t payload_fnv1a64{0};
};

struct WireSigParam {
    std::uint8_t semantic{0};
    std::uint8_t value_type{0};
    std::uint8_t interpolation{0};
    std::uint8_t pad{0};
    std::uint32_t semantic_index{0};
};

struct WireResourceDecl {
    std::uint8_t kind{0};
    std::uint8_t pad[3]{0, 0, 0};
    std::uint32_t shader_register{0};
    std::uint32_t register_space{0};
    std::uint32_t stride_or_cbv_vec4_count{0};
};

struct WireOperand {
    std::uint8_t kind{0};
    std::uint8_t swizzle[4]{0, 1, 2, 3};
    std::uint8_t negate{0};
    std::uint8_t abs{0};
    std::uint8_t pad{0};
    std::uint32_t index{0};
    float imm_f32[4]{0.0f, 0.0f, 0.0f, 0.0f};
    std::uint32_t imm_u32[4]{0, 0, 0, 0};
};

struct WireInstruction {
    std::uint16_t opcode{0};
    std::uint8_t write_mask{0x0Fu};
    std::uint8_t pad{0};
    std::uint32_t aux_index{0};
    WireOperand dst{};
    WireOperand src[3]{};
};

[[nodiscard]] WireOperand to_wire_operand(const IrOperand& op) noexcept {
    WireOperand w{};
    w.kind = static_cast<std::uint8_t>(op.kind);
    std::memcpy(w.swizzle, op.swizzle.data(), 4);
    w.negate = op.negate ? 1u : 0u;
    w.abs = op.abs ? 1u : 0u;
    w.index = op.index;
    std::memcpy(w.imm_f32, op.imm_f32.data(), sizeof(w.imm_f32));
    std::memcpy(w.imm_u32, op.imm_u32.data(), sizeof(w.imm_u32));
    return w;
}

[[nodiscard]] IrOperand from_wire_operand(const WireOperand& w) noexcept {
    IrOperand op{};
    op.kind = static_cast<IrOperandKind>(w.kind);
    std::memcpy(op.swizzle.data(), w.swizzle, 4);
    op.negate = (w.negate != 0u);
    op.abs = (w.abs != 0u);
    op.index = w.index;
    std::memcpy(op.imm_f32.data(), w.imm_f32, sizeof(w.imm_f32));
    std::memcpy(op.imm_u32.data(), w.imm_u32, sizeof(w.imm_u32));
    return op;
}

[[nodiscard]] IrCacheKey compute_module_hash(const GuestShaderIrModule& mod) noexcept {
    Hash128 h{};
    h.feed_pod(mod.stage);
    h.feed_pod(mod.num_temps);
    h.feed_pod(mod.compute_threads_x);
    h.feed_pod(mod.compute_threads_y);
    h.feed_pod(mod.compute_threads_z);
    const std::uint64_t elen = mod.entry_name.size();
    h.feed_pod(elen);
    if (elen > 0) {
        h.feed(mod.entry_name.data(), mod.entry_name.size());
    }
    const std::uint64_t n_in = mod.inputs.size();
    h.feed_pod(n_in);
    for (const auto& p : mod.inputs) {
        h.feed_pod(p.semantic);
        h.feed_pod(p.semantic_index);
        h.feed_pod(p.value_type);
        h.feed_pod(p.interpolation);
    }
    const std::uint64_t n_out = mod.outputs.size();
    h.feed_pod(n_out);
    for (const auto& p : mod.outputs) {
        h.feed_pod(p.semantic);
        h.feed_pod(p.semantic_index);
        h.feed_pod(p.value_type);
        h.feed_pod(p.interpolation);
    }
    const std::uint64_t n_res = mod.resources.size();
    h.feed_pod(n_res);
    for (const auto& r : mod.resources) {
        h.feed_pod(r.kind);
        h.feed_pod(r.shader_register);
        h.feed_pod(r.register_space);
        h.feed_pod(r.stride_or_cbv_vec4_count);
    }
    const std::uint64_t n_ins = mod.instructions.size();
    h.feed_pod(n_ins);
    for (const auto& ins : mod.instructions) {
        const WireInstruction w{
            .opcode = static_cast<std::uint16_t>(ins.opcode),
            .write_mask = ins.write_mask,
            .pad = 0,
            .aux_index = ins.aux_index,
            .dst = to_wire_operand(ins.dst),
            .src = {
                to_wire_operand(ins.src[0]),
                to_wire_operand(ins.src[1]),
                to_wire_operand(ins.src[2]),
            },
        };
        h.feed_pod(w);
    }
    IrCacheKey k{h.lo, h.hi};
    if (k.lo == 0 && k.hi == 0) {
        k.lo = 1ULL;
    }
    return k;
}

[[nodiscard]] bool is_system_semantic(IrSemantic s) noexcept {
    switch (s) {
        case IrSemantic::SvVertexId:
        case IrSemantic::SvInstanceId:
        case IrSemantic::SvPosition:
        case IrSemantic::SvTarget:
        case IrSemantic::SvDepth:
        case IrSemantic::SvDispatchThreadId:
        case IrSemantic::SvGroupThreadId:
        case IrSemantic::SvGroupId:
        case IrSemantic::SvIsFrontFace:
            return true;
        default:
            return false;
    }
}

[[nodiscard]] std::string_view semantic_hlsl_name(IrSemantic s) noexcept {
    switch (s) {
        case IrSemantic::Position: return "POSITION";
        case IrSemantic::Normal: return "NORMAL";
        case IrSemantic::TexCoord: return "TEXCOORD";
        case IrSemantic::Color: return "COLOR";
        case IrSemantic::Tangent: return "TANGENT";
        case IrSemantic::SvVertexId: return "SV_VertexID";
        case IrSemantic::SvInstanceId: return "SV_InstanceID";
        case IrSemantic::SvPosition: return "SV_Position";
        case IrSemantic::SvTarget: return "SV_Target";
        case IrSemantic::SvDepth: return "SV_Depth";
        case IrSemantic::SvDispatchThreadId: return "SV_DispatchThreadID";
        case IrSemantic::SvGroupThreadId: return "SV_GroupThreadID";
        case IrSemantic::SvGroupId: return "SV_GroupID";
        case IrSemantic::SvIsFrontFace: return "SV_IsFrontFace";
    }
    return "TEXCOORD";
}

[[nodiscard]] std::string_view value_type_hlsl(IrValueType t) noexcept {
    switch (t) {
        case IrValueType::Float4: return "float4";
        case IrValueType::Uint4: return "uint4";
        case IrValueType::Int4: return "int4";
        case IrValueType::Float: return "float";
    }
    return "float4";
}

[[nodiscard]] std::string_view interp_prefix(IrInterpolationMode m, bool is_integer) noexcept {
    if (is_integer) {
        return "nointerpolation ";
    }
    switch (m) {
        case IrInterpolationMode::Linear: return "";
        case IrInterpolationMode::NoInterpolation: return "nointerpolation ";
        case IrInterpolationMode::LinearCentroid: return "centroid ";
        case IrInterpolationMode::LinearNoPerspective: return "noperspective ";
    }
    return "";
}

[[nodiscard]] bool is_valid_opcode(IrOpcode op) noexcept {
    return static_cast<std::uint16_t>(op) <= static_cast<std::uint16_t>(IrOpcode::Return);
}

[[nodiscard]] std::string format_float(float v) {
    if (!std::isfinite(v)) {
        return "0.0f";
    }
    std::ostringstream oss;
    oss << std::setprecision(9) << v;
    std::string s = oss.str();
    if (s.find('.') == std::string::npos && s.find('e') == std::string::npos &&
        s.find('E') == std::string::npos) {
        s += ".0";
    }
    s += 'f';
    return s;
}

[[nodiscard]] std::string swizzle_suffix(const std::array<std::uint8_t, 4>& sw) {
    static constexpr char kCh[4] = {'x', 'y', 'z', 'w'};
    std::string s = ".";
    s.push_back(kCh[sw[0] & 3u]);
    s.push_back(kCh[sw[1] & 3u]);
    s.push_back(kCh[sw[2] & 3u]);
    s.push_back(kCh[sw[3] & 3u]);
    return s;
}

[[nodiscard]] std::string mask_suffix(std::uint8_t mask) {
    static constexpr char kCh[4] = {'x', 'y', 'z', 'w'};
    const std::uint8_t m = (mask & 0x0Fu) == 0u ? 0x0Fu : static_cast<std::uint8_t>(mask & 0x0Fu);
    std::string s = ".";
    for (int i = 0; i < 4; ++i) {
        if ((m & (1u << i)) != 0u) {
            s.push_back(kCh[i]);
        }
    }
    return s;
}

[[nodiscard]] std::string emit_src_f4(const GuestShaderIrModule& mod, const IrOperand& op) {
    std::string base;
    switch (op.kind) {
        case IrOperandKind::TempReg:
            base = "r" + std::to_string(op.index) + swizzle_suffix(op.swizzle);
            break;
        case IrOperandKind::InputParam: {
            const auto& inp = mod.inputs[op.index];
            std::string field = "pz_in.in_" + std::to_string(op.index);
            if (mod.stage == GuestShaderStage::Compute) {
                if (inp.semantic == IrSemantic::SvDispatchThreadId) {
                    field = "float4(float3(pz_dtid), 0.0f)";
                } else if (inp.semantic == IrSemantic::SvGroupThreadId) {
                    field = "float4(float3(pz_gtid), 0.0f)";
                } else if (inp.semantic == IrSemantic::SvGroupId) {
                    field = "float4(float3(pz_gid), 0.0f)";
                } else {
                    field = "float4(0.0f, 0.0f, 0.0f, 0.0f)";
                }
            } else if (inp.semantic == IrSemantic::SvVertexId || inp.semantic == IrSemantic::SvInstanceId) {
                field = "float4((float)pz_in.in_" + std::to_string(op.index) + ", 0.0f, 0.0f, 0.0f)";
            } else if (inp.semantic == IrSemantic::SvIsFrontFace) {
                field = "float4(pz_in.in_" + std::to_string(op.index) + " ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f)";
            } else if (inp.value_type == IrValueType::Float) {
                field = "float4(pz_in.in_" + std::to_string(op.index) + ", 0.0f, 0.0f, 0.0f)";
            } else if (inp.value_type == IrValueType::Uint4 || inp.value_type == IrValueType::Int4) {
                field = "float4(pz_in.in_" + std::to_string(op.index) + ")";
            }
            base = "(" + field + ")" + swizzle_suffix(op.swizzle);
            break;
        }
        case IrOperandKind::OutputParam:
            base = "(pz_out.out_" + std::to_string(op.index) + ")" + swizzle_suffix(op.swizzle);
            break;
        case IrOperandKind::ImmediateF32x4:
            base = "float4(" + format_float(op.imm_f32[0]) + ", " + format_float(op.imm_f32[1]) + ", " +
                   format_float(op.imm_f32[2]) + ", " + format_float(op.imm_f32[3]) + ")";
            break;
        case IrOperandKind::ImmediateU32x4:
            base = "float4((float)" + std::to_string(op.imm_u32[0]) + "u, (float)" +
                   std::to_string(op.imm_u32[1]) + "u, (float)" + std::to_string(op.imm_u32[2]) +
                   "u, (float)" + std::to_string(op.imm_u32[3]) + "u)";
            break;
        case IrOperandKind::Unused:
        case IrOperandKind::ResourceSlot:
        default:
            base = "float4(0.0f, 0.0f, 0.0f, 0.0f)";
            break;
    }
    if (op.abs) {
        base = "abs(" + base + ")";
    }
    if (op.negate) {
        base = "(-(" + base + "))";
    }
    return base;
}

[[nodiscard]] std::string emit_dst_assign(
    const GuestShaderIrModule& mod,
    const IrOperand& dst,
    std::uint8_t write_mask,
    const std::string& rhs_f4) {
    if (dst.kind == IrOperandKind::TempReg) {
        const std::string m = mask_suffix(write_mask);
        return "r" + std::to_string(dst.index) + m + " = (" + rhs_f4 + ")" + m + ";";
    }
    if (dst.kind == IrOperandKind::OutputParam) {
        const auto& outp = mod.outputs[dst.index];
        if (outp.semantic == IrSemantic::SvDepth || outp.value_type == IrValueType::Float) {
            return "pz_out.out_" + std::to_string(dst.index) + " = (" + rhs_f4 + ").x;";
        }
        if (outp.value_type == IrValueType::Uint4) {
            const std::string m = mask_suffix(write_mask);
            return "pz_out.out_" + std::to_string(dst.index) + m + " = asuint((" + rhs_f4 + ")" + m + ");";
        }
        if (outp.value_type == IrValueType::Int4) {
            const std::string m = mask_suffix(write_mask);
            return "pz_out.out_" + std::to_string(dst.index) + m + " = asint((" + rhs_f4 + ")" + m + ");";
        }
        const std::string m = mask_suffix(write_mask);
        return "pz_out.out_" + std::to_string(dst.index) + m + " = (" + rhs_f4 + ")" + m + ";";
    }
    return "";
}

// =============================================================================
// Process-Pinned In-Process Windows SDK DXC Runtime (dxil.dll + dxcompiler.dll)
// =============================================================================

struct InProcessDxcRuntime {
    using FnDxcCreateInstance = HRESULT(WINAPI*)(REFCLSID rclsid, REFIID riid, LPVOID* ppv);

    std::mutex init_mutex{};
    bool initialized{false};
    bool loaded{false};
    HMODULE dxil_module{nullptr};
    HMODULE dxcompiler_module{nullptr};
    FnDxcCreateInstance create_instance{nullptr};
    std::string init_error{};

    static InProcessDxcRuntime& instance() noexcept {
        static InProcessDxcRuntime rt;
        return rt;
    }

    bool ensure_loaded() noexcept {
        std::lock_guard lock(init_mutex);
        if (initialized) {
            return loaded;
        }
        initialized = true;

        auto try_load_from_dir = [&](const wchar_t* dir_path) noexcept -> bool {
            std::wstring dxil_p = std::wstring(dir_path) + L"\\dxil.dll";
            std::wstring dxc_p = std::wstring(dir_path) + L"\\dxcompiler.dll";
            // Load dxil.dll FIRST so dxcompiler.dll signs every compiled DXIL container in-process!
            HMODULE h_dxil = LoadLibraryExW(
                dxil_p.c_str(), nullptr,
                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
            if (h_dxil == nullptr) {
                return false;
            }
            HMODULE h_dxc = LoadLibraryExW(
                dxc_p.c_str(), nullptr,
                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
            if (h_dxc == nullptr) {
                FreeLibrary(h_dxil);
                return false;
            }
            auto fn = reinterpret_cast<FnDxcCreateInstance>(GetProcAddress(h_dxc, "DxcCreateInstance"));
            if (fn == nullptr) {
                FreeLibrary(h_dxc);
                FreeLibrary(h_dxil);
                return false;
            }
            // Pin both DLLs for process lifetime to avoid teardown ordering races with COM/DXC.
            HMODULE pin_ignored = nullptr;
            (void)GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                reinterpret_cast<LPCWSTR>(h_dxil), &pin_ignored);
            (void)GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                reinterpret_cast<LPCWSTR>(h_dxc), &pin_ignored);
            dxil_module = h_dxil;
            dxcompiler_module = h_dxc;
            create_instance = fn;
            return true;
        };

        // 1. Check standard Windows SDK 10.0.22621.0 x64 path (verified present on host)
        const wchar_t* sdk_dirs[] = {
            L"C:\\Program Files (x86)\\Windows Kits\\10\\bin\\10.0.22621.0\\x64",
            L"C:\\Program Files (x86)\\Windows Kits\\10\\bin\\10.0.26100.0\\x64",
            L"C:\\Program Files (x86)\\Windows Kits\\10\\bin\\10.0.22000.0\\x64",
            L"C:\\Program Files (x86)\\Windows Kits\\10\\bin\\10.0.19041.0\\x64",
        };
        for (const wchar_t* dir : sdk_dirs) {
            if (try_load_from_dir(dir)) {
                loaded = true;
                return true;
            }
        }

        // 2. Try executable directory
        wchar_t exe_buf[MAX_PATH]{};
        const DWORD exe_len = GetModuleFileNameW(nullptr, exe_buf, MAX_PATH);
        if (exe_len > 0 && exe_len < MAX_PATH) {
            std::wstring exe_dir(exe_buf, exe_len);
            const std::size_t slash = exe_dir.find_last_of(L"\\/");
            if (slash != std::wstring::npos) {
                exe_dir.resize(slash);
                if (try_load_from_dir(exe_dir.c_str())) {
                    loaded = true;
                    return true;
                }
            }
        }

        // 3. Fallback: standard system/PATH search
        HMODULE h_dxil = LoadLibraryW(L"dxil.dll");
        HMODULE h_dxc = LoadLibraryW(L"dxcompiler.dll");
        if (h_dxil != nullptr && h_dxc != nullptr) {
            auto fn = reinterpret_cast<FnDxcCreateInstance>(GetProcAddress(h_dxc, "DxcCreateInstance"));
            if (fn != nullptr) {
                dxil_module = h_dxil;
                dxcompiler_module = h_dxc;
                create_instance = fn;
                loaded = true;
                return true;
            }
        }
        if (h_dxc != nullptr) {
            FreeLibrary(h_dxc);
        }
        if (h_dxil != nullptr) {
            FreeLibrary(h_dxil);
        }
        init_error = "failed to load Windows SDK dxil.dll and dxcompiler.dll";
        return false;
    }
};

// Validates that compiled output is a genuine signed DXBC container with a non-empty DXIL chunk.
[[nodiscard]] bool verify_dxil_container(std::span<const std::byte> bytes) noexcept {
    if (bytes.size() < 36u) {
        return false;
    }
    const auto* u8 = reinterpret_cast<const std::uint8_t*>(bytes.data());
    if (u8[0] != 'D' || u8[1] != 'X' || u8[2] != 'B' || u8[3] != 'C') {
        return false;
    }
    // Check 16-byte hash digest [4..19] is non-zero (proves dxil.dll signed the container!)
    bool non_zero_digest = false;
    for (std::size_t i = 4u; i < 20u; ++i) {
        if (u8[i] != 0u) {
            non_zero_digest = true;
            break;
        }
    }
    if (!non_zero_digest) {
        return false;
    }

    std::uint32_t total_size = 0;
    std::uint32_t part_count = 0;
    std::memcpy(&total_size, u8 + 24, sizeof(total_size));
    std::memcpy(&part_count, u8 + 28, sizeof(part_count));
    if (total_size != bytes.size() || part_count == 0u || part_count > 64u) {
        return false;
    }
    const std::size_t offsets_end = 32u + static_cast<std::size_t>(part_count) * 4u;
    if (offsets_end > bytes.size()) {
        return false;
    }
    for (std::uint32_t i = 0; i < part_count; ++i) {
        std::uint32_t off = 0;
        std::memcpy(&off, u8 + 32u + static_cast<std::size_t>(i) * 4u, sizeof(off));
        if (static_cast<std::size_t>(off) + 8u > bytes.size()) {
            return false;
        }
        std::uint32_t chunk_sz = 0;
        std::memcpy(&chunk_sz, u8 + off + 4u, sizeof(chunk_sz));
        if (u8[off + 0] == 'D' && u8[off + 1] == 'X' && u8[off + 2] == 'I' && u8[off + 3] == 'L' &&
            chunk_sz > 0u && static_cast<std::size_t>(off) + 8u + chunk_sz <= bytes.size()) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] ShaderReflectionInfo extract_reflection(
    const GuestShaderIrModule& mod,
    const IrCacheKey& key) {
    ShaderReflectionInfo r{};
    r.stage = mod.stage;
    r.ir_hash_lo = key.lo;
    r.ir_hash_hi = key.hi;
    r.inputs = mod.inputs;
    r.outputs = mod.outputs;
    r.resources = mod.resources;
    r.compute_threads = {mod.compute_threads_x, mod.compute_threads_y, mod.compute_threads_z};
    for (const auto& outp : mod.outputs) {
        if (outp.semantic == IrSemantic::SvDepth) {
            r.writes_depth = true;
        } else if (outp.semantic == IrSemantic::SvTarget && outp.semantic_index < 8u) {
            r.rtv_output_mask |= static_cast<std::uint8_t>(1u << outp.semantic_index);
        }
    }
    for (const auto& ins : mod.instructions) {
        if (ins.opcode == IrOpcode::DiscardIfNegative) {
            r.uses_discard = true;
        }
    }
    return r;
}

}  // namespace

// =============================================================================
// GuestShaderIrModule Binary Serialization ("PZSH" v1 + FNV-1a64 CRC)
// =============================================================================

core::Result<std::vector<std::byte>> GuestShaderIrModule::serialize(
    const GuestShaderIrModule& mod) noexcept {
    if (mod.entry_name.empty() || mod.entry_name.size() > 128u ||
        mod.inputs.size() > kMaxIrParams || mod.outputs.size() > kMaxIrParams ||
        mod.resources.size() > kMaxIrResources || mod.instructions.size() > kMaxIrInstructions) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "GuestShaderIrModule exceeds serialization bounds"));
    }

    try {
        std::vector<std::byte> payload;
        auto append_raw = [&payload](const void* p, std::size_t n) {
            const std::size_t off = payload.size();
            payload.resize(off + n);
            if (n > 0) {
                std::memcpy(payload.data() + off, p, n);
            }
        };

        append_raw(mod.entry_name.data(), mod.entry_name.size());
        for (const auto& p : mod.inputs) {
            const WireSigParam wp{
                static_cast<std::uint8_t>(p.semantic),
                static_cast<std::uint8_t>(p.value_type),
                static_cast<std::uint8_t>(p.interpolation),
                0u,
                p.semantic_index,
            };
            append_raw(&wp, sizeof(wp));
        }
        for (const auto& p : mod.outputs) {
            const WireSigParam wp{
                static_cast<std::uint8_t>(p.semantic),
                static_cast<std::uint8_t>(p.value_type),
                static_cast<std::uint8_t>(p.interpolation),
                0u,
                p.semantic_index,
            };
            append_raw(&wp, sizeof(wp));
        }
        for (const auto& r : mod.resources) {
            const WireResourceDecl wr{
                static_cast<std::uint8_t>(r.kind),
                {0, 0, 0},
                r.shader_register,
                r.register_space,
                r.stride_or_cbv_vec4_count,
            };
            append_raw(&wr, sizeof(wr));
        }
        for (const auto& ins : mod.instructions) {
            const WireInstruction wi{
                static_cast<std::uint16_t>(ins.opcode),
                ins.write_mask,
                0u,
                ins.aux_index,
                to_wire_operand(ins.dst),
                {
                    to_wire_operand(ins.src[0]),
                    to_wire_operand(ins.src[1]),
                    to_wire_operand(ins.src[2]),
                },
            };
            append_raw(&wi, sizeof(wi));
        }

        PzshBinaryHeader hdr{};
        hdr.stage = static_cast<std::uint32_t>(mod.stage);
        hdr.num_temps = mod.num_temps;
        hdr.threads_x = mod.compute_threads_x;
        hdr.threads_y = mod.compute_threads_y;
        hdr.threads_z = mod.compute_threads_z;
        hdr.entry_len = static_cast<std::uint32_t>(mod.entry_name.size());
        hdr.num_inputs = static_cast<std::uint32_t>(mod.inputs.size());
        hdr.num_outputs = static_cast<std::uint32_t>(mod.outputs.size());
        hdr.num_resources = static_cast<std::uint32_t>(mod.resources.size());
        hdr.num_instructions = static_cast<std::uint32_t>(mod.instructions.size());
        hdr.payload_bytes = static_cast<std::uint64_t>(payload.size());
        hdr.payload_fnv1a64 = fnv1a64(payload);

        std::vector<std::byte> out(sizeof(hdr) + payload.size());
        std::memcpy(out.data(), &hdr, sizeof(hdr));
        if (!payload.empty()) {
            std::memcpy(out.data() + sizeof(hdr), payload.data(), payload.size());
        }
        return out;
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to serialize GuestShaderIrModule"));
    }
}

core::Result<GuestShaderIrModule> GuestShaderIrModule::deserialize(
    std::span<const std::byte> pzsh_bytes) noexcept {
    if (pzsh_bytes.size() < sizeof(PzshBinaryHeader)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "PZSH binary too small for header"));
    }
    PzshBinaryHeader hdr{};
    std::memcpy(&hdr, pzsh_bytes.data(), sizeof(hdr));
    if (std::memcmp(hdr.magic, kPzshMagic, 4) != 0 || hdr.version != kPzshFormatVersion) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid PZSH magic or unsupported version"));
    }
    const std::size_t rem = pzsh_bytes.size() - sizeof(PzshBinaryHeader);
    if (hdr.payload_bytes != static_cast<std::uint64_t>(rem)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "PZSH payload_bytes length mismatch"));
    }
    const std::span<const std::byte> payload = pzsh_bytes.subspan(sizeof(PzshBinaryHeader));
    if (fnv1a64(payload) != hdr.payload_fnv1a64) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "PZSH payload FNV-1a64 checksum mismatch"));
    }
    if (hdr.entry_len == 0u || hdr.entry_len > 128u ||
        hdr.num_inputs > kMaxIrParams || hdr.num_outputs > kMaxIrParams ||
        hdr.num_resources > kMaxIrResources || hdr.num_instructions > kMaxIrInstructions) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds, "PZSH header counts exceed limits"));
    }
    const std::size_t expected_payload =
        static_cast<std::size_t>(hdr.entry_len) +
        static_cast<std::size_t>(hdr.num_inputs + hdr.num_outputs) * sizeof(WireSigParam) +
        static_cast<std::size_t>(hdr.num_resources) * sizeof(WireResourceDecl) +
        static_cast<std::size_t>(hdr.num_instructions) * sizeof(WireInstruction);
    if (expected_payload != payload.size()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "PZSH payload byte layout mismatch"));
    }

    try {
        GuestShaderIrModule mod{};
        mod.stage = static_cast<GuestShaderStage>(hdr.stage);
        mod.num_temps = hdr.num_temps;
        mod.compute_threads_x = hdr.threads_x;
        mod.compute_threads_y = hdr.threads_y;
        mod.compute_threads_z = hdr.threads_z;

        std::size_t cursor = 0;
        mod.entry_name.assign(
            reinterpret_cast<const char*>(payload.data() + cursor), hdr.entry_len);
        cursor += hdr.entry_len;

        mod.inputs.reserve(hdr.num_inputs);
        for (std::uint32_t i = 0; i < hdr.num_inputs; ++i) {
            WireSigParam wp{};
            std::memcpy(&wp, payload.data() + cursor, sizeof(wp));
            cursor += sizeof(wp);
            mod.inputs.push_back(IrSignatureParam{
                static_cast<IrSemantic>(wp.semantic),
                wp.semantic_index,
                static_cast<IrValueType>(wp.value_type),
                static_cast<IrInterpolationMode>(wp.interpolation),
            });
        }
        mod.outputs.reserve(hdr.num_outputs);
        for (std::uint32_t i = 0; i < hdr.num_outputs; ++i) {
            WireSigParam wp{};
            std::memcpy(&wp, payload.data() + cursor, sizeof(wp));
            cursor += sizeof(wp);
            mod.outputs.push_back(IrSignatureParam{
                static_cast<IrSemantic>(wp.semantic),
                wp.semantic_index,
                static_cast<IrValueType>(wp.value_type),
                static_cast<IrInterpolationMode>(wp.interpolation),
            });
        }
        mod.resources.reserve(hdr.num_resources);
        for (std::uint32_t i = 0; i < hdr.num_resources; ++i) {
            WireResourceDecl wr{};
            std::memcpy(&wr, payload.data() + cursor, sizeof(wr));
            cursor += sizeof(wr);
            mod.resources.push_back(IrResourceDecl{
                static_cast<IrResourceKind>(wr.kind),
                wr.shader_register,
                wr.register_space,
                wr.stride_or_cbv_vec4_count,
            });
        }
        mod.instructions.reserve(hdr.num_instructions);
        for (std::uint32_t i = 0; i < hdr.num_instructions; ++i) {
            WireInstruction wi{};
            std::memcpy(&wi, payload.data() + cursor, sizeof(wi));
            cursor += sizeof(wi);
            mod.instructions.push_back(IrInstruction{
                .opcode = static_cast<IrOpcode>(wi.opcode),
                .dst = from_wire_operand(wi.dst),
                .write_mask = wi.write_mask,
                .src = {
                    from_wire_operand(wi.src[0]),
                    from_wire_operand(wi.src[1]),
                    from_wire_operand(wi.src[2]),
                },
                .aux_index = wi.aux_index,
            });
        }
        return mod;
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to deserialize GuestShaderIrModule"));
    }
}

// =============================================================================
// ShaderTranslator (Lock Level 0.46 Cache + In-Process IDxcCompiler3)
// =============================================================================

struct ShaderTranslator::Impl {
    mutable memory::ContentionSharedMutex cache_mutex{};  // Lock Level 0.46
    std::unordered_map<IrCacheKey, TranslatedShaderArtifact, IrCacheKeyHash> cache{};
    std::atomic<std::uint64_t> cache_hits{0};
    std::atomic<std::uint64_t> cache_misses{0};
    std::atomic<std::uint64_t> translations_failed{0};
    std::atomic<std::uint64_t> unsupported_rejections{0};
    std::atomic<std::uint64_t> total_compile_time_ns{0};
    bool dxc_loaded{false};
};

void ShaderTranslator::ImplDeleter::operator()(Impl* p) const noexcept {
    delete p;
}

ShaderTranslator::ShaderTranslator(std::unique_ptr<Impl, ImplDeleter> impl) noexcept
    : impl_(std::move(impl)) {}

ShaderTranslator::~ShaderTranslator() noexcept = default;

core::Result<std::unique_ptr<ShaderTranslator>> ShaderTranslator::create() noexcept {
    try {
        std::unique_ptr<Impl, ImplDeleter> impl(new Impl());
        impl->dxc_loaded = InProcessDxcRuntime::instance().ensure_loaded();
        if (!impl->dxc_loaded) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::UnsupportedFeature,
                "Windows SDK dxil.dll / dxcompiler.dll could not be loaded for in-process DXIL compilation"));
        }
        return std::unique_ptr<ShaderTranslator>(new ShaderTranslator(std::move(impl)));
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "out of memory creating ShaderTranslator"));
    }
}

core::Status ShaderTranslator::verify_ir(const GuestShaderIrModule& mod) const noexcept {
    auto reject_unsupported = [this](std::string_view detail, std::uint64_t code) noexcept -> core::Status {
        if (impl_) {
            impl_->unsupported_rejections.fetch_add(1, std::memory_order_relaxed);
        }
        core::CompatibilityDiagnostics::instance().record(
            core::DiagnosticCategory::UnsupportedShaderConstruct,
            core::ErrorCategory::UnsupportedFeature,
            "pz_graphics::ShaderTranslator",
            detail,
            code);
        return std::unexpected(core::Error::make(core::ErrorCategory::UnsupportedFeature, detail));
    };

    if (mod.stage != GuestShaderStage::Vertex &&
        mod.stage != GuestShaderStage::Pixel &&
        mod.stage != GuestShaderStage::Compute) {
        return reject_unsupported(
            "unsupported guest shader stage (only Vertex, Pixel, Compute supported in M8; Geometry/Hull/Domain/Mesh/Raytracing rejected per ADR-037)",
            static_cast<std::uint64_t>(mod.stage));
    }

    if (mod.entry_name.empty() || mod.entry_name.size() > 128u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "shader entry_name must be 1..128 characters"));
    }
    for (const char c : mod.entry_name) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_';
        if (!ok) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "shader entry_name contains non-identifier characters"));
        }
    }
    if (mod.num_temps > kMaxIrTempRegisters || mod.inputs.size() > kMaxIrParams ||
        mod.outputs.size() > kMaxIrParams || mod.resources.size() > kMaxIrResources ||
        mod.instructions.empty() || mod.instructions.size() > kMaxIrInstructions) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds, "GuestShaderIrModule exceeds register/param/instruction limits"));
    }

    if (mod.stage == GuestShaderStage::Compute) {
        const std::uint64_t tg = static_cast<std::uint64_t>(mod.compute_threads_x) *
                                 static_cast<std::uint64_t>(mod.compute_threads_y) *
                                 static_cast<std::uint64_t>(mod.compute_threads_z);
        if (mod.compute_threads_x == 0u || mod.compute_threads_y == 0u ||
            mod.compute_threads_z == 0u || mod.compute_threads_z > 64u || tg > 1024ULL) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "invalid compute threadgroup dimensions (must satisfy non-zero, z<=64, x*y*z<=1024)"));
        }
    }

    std::int32_t vs_sv_pos_output = -1;
    if (mod.stage == GuestShaderStage::Vertex) {
        for (std::size_t i = 0; i < mod.outputs.size(); ++i) {
            if (mod.outputs[i].semantic == IrSemantic::SvPosition) {
                vs_sv_pos_output = static_cast<std::int32_t>(i);
            }
        }
        if (vs_sv_pos_output < 0) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "Vertex shader IR must declare an SvPosition output"));
        }
    }
    if (mod.stage == GuestShaderStage::Pixel) {
        for (const auto& o : mod.outputs) {
            if (o.semantic == IrSemantic::SvTarget && o.semantic_index >= 8u) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::OutOfBounds, "Pixel shader SvTarget index must be in [0..7]"));
            }
        }
    }

    auto validate_operand = [&](const IrOperand& op, bool is_dst) noexcept -> core::Status {
        for (const std::uint8_t s : op.swizzle) {
            if (s > 3u) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument, "IR operand swizzle component out of range [0..3]"));
            }
        }
        switch (op.kind) {
            case IrOperandKind::Unused:
                return {};
            case IrOperandKind::TempReg:
                if (op.index >= mod.num_temps) {
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::OutOfBounds, "IR TempReg index >= num_temps"));
                }
                return {};
            case IrOperandKind::InputParam:
                if (is_dst || op.index >= mod.inputs.size()) {
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::OutOfBounds, "invalid IR InputParam operand"));
                }
                return {};
            case IrOperandKind::OutputParam:
                if (op.index >= mod.outputs.size()) {
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::OutOfBounds, "IR OutputParam index >= outputs.size()"));
                }
                return {};
            case IrOperandKind::ImmediateF32x4:
            case IrOperandKind::ImmediateU32x4:
                if (is_dst) {
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::InvalidArgument, "IR immediate cannot be a destination operand"));
                }
                return {};
            case IrOperandKind::ResourceSlot:
                if (is_dst || op.index >= mod.resources.size()) {
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::OutOfBounds, "IR ResourceSlot index >= resources.size()"));
                }
                return {};
        }
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "unknown IrOperandKind"));
    };

    bool vs_wrote_sv_pos = false;
    for (const auto& ins : mod.instructions) {
        const auto raw_op = static_cast<std::uint16_t>(ins.opcode);
        if (raw_op >= 0xFF00u || !is_valid_opcode(ins.opcode)) {
            return reject_unsupported(
                "unsupported guest shader IR opcode (ADR-037)", static_cast<std::uint64_t>(raw_op));
        }
        if ((ins.write_mask & ~0x0Fu) != 0u) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "IR write_mask must be in [0..0xF]"));
        }
        if (auto st = validate_operand(ins.dst, true); !st.has_value()) {
            return st;
        }
        for (const auto& s : ins.src) {
            if (auto st = validate_operand(s, false); !st.has_value()) {
                return st;
            }
        }
        if (ins.dst.kind == IrOperandKind::OutputParam &&
            static_cast<std::int32_t>(ins.dst.index) == vs_sv_pos_output) {
            vs_wrote_sv_pos = true;
        }

        // Stage-restricted & resource-typed opcode checks
        if (ins.opcode == IrOpcode::DiscardIfNegative && mod.stage != GuestShaderStage::Pixel) {
            return reject_unsupported(
                "DiscardIfNegative is legal only in Pixel stage", static_cast<std::uint64_t>(raw_op));
        }
        if (ins.opcode == IrOpcode::GroupBarrierWithSync && mod.stage != GuestShaderStage::Compute) {
            return reject_unsupported(
                "GroupBarrierWithSync is legal only in Compute stage", static_cast<std::uint64_t>(raw_op));
        }
        if ((ins.opcode == IrOpcode::StoreByteBuffer4 ||
             ins.opcode == IrOpcode::StoreStructElem ||
             ins.opcode == IrOpcode::AtomicAddU32) &&
            mod.stage == GuestShaderStage::Vertex) {
            return reject_unsupported(
                "UAV writes/atomics are unsupported in Vertex stage (ADR-037)", static_cast<std::uint64_t>(raw_op));
        }

        if (ins.opcode == IrOpcode::LoadCbvVec4) {
            if (ins.src[0].kind != IrOperandKind::ResourceSlot ||
                mod.resources[ins.src[0].index].kind != IrResourceKind::ConstantBuffer) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument, "LoadCbvVec4 src[0] must reference a ConstantBuffer"));
            }
            if (ins.aux_index >= mod.resources[ins.src[0].index].stride_or_cbv_vec4_count) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::OutOfBounds, "LoadCbvVec4 aux_index exceeds CBV vec4 count"));
            }
        }
        if (ins.opcode == IrOpcode::SampleTex2D || ins.opcode == IrOpcode::SampleTex2DLevel) {
            if (ins.src[0].kind != IrOperandKind::ResourceSlot ||
                (mod.resources[ins.src[0].index].kind != IrResourceKind::Texture2D &&
                 mod.resources[ins.src[0].index].kind != IrResourceKind::Texture2DArray)) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument, "SampleTex2D src[0] must reference Texture2D/Texture2DArray"));
            }
            if (ins.aux_index >= mod.resources.size() ||
                mod.resources[ins.aux_index].kind != IrResourceKind::Sampler) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument, "SampleTex2D aux_index must reference a Sampler resource"));
            }
        }
        if (ins.opcode == IrOpcode::LoadTex2D) {
            if (ins.src[0].kind != IrOperandKind::ResourceSlot ||
                (mod.resources[ins.src[0].index].kind != IrResourceKind::Texture2D &&
                 mod.resources[ins.src[0].index].kind != IrResourceKind::RWTexture2D)) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument, "LoadTex2D src[0] must reference Texture2D/RWTexture2D"));
            }
        }
        if (ins.opcode == IrOpcode::LoadByteBuffer4) {
            if (ins.src[0].kind != IrOperandKind::ResourceSlot ||
                (mod.resources[ins.src[0].index].kind != IrResourceKind::ByteAddressBuffer &&
                 mod.resources[ins.src[0].index].kind != IrResourceKind::RWByteAddressBuffer)) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument, "LoadByteBuffer4 src[0] must reference ByteAddressBuffer"));
            }
        }
        if (ins.opcode == IrOpcode::StoreByteBuffer4 || ins.opcode == IrOpcode::AtomicAddU32) {
            if (ins.src[0].kind != IrOperandKind::ResourceSlot ||
                mod.resources[ins.src[0].index].kind != IrResourceKind::RWByteAddressBuffer) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument, "StoreByteBuffer4/AtomicAddU32 src[0] must reference RWByteAddressBuffer"));
            }
        }
        if (ins.opcode == IrOpcode::LoadStructElem) {
            if (ins.src[0].kind != IrOperandKind::ResourceSlot ||
                (mod.resources[ins.src[0].index].kind != IrResourceKind::StructuredBuffer &&
                 mod.resources[ins.src[0].index].kind != IrResourceKind::RWStructuredBuffer)) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument, "LoadStructElem src[0] must reference StructuredBuffer"));
            }
        }
        if (ins.opcode == IrOpcode::StoreStructElem) {
            if (ins.src[0].kind != IrOperandKind::ResourceSlot ||
                (mod.resources[ins.src[0].index].kind != IrResourceKind::RWStructuredBuffer &&
                 mod.resources[ins.src[0].index].kind != IrResourceKind::RWTexture2D)) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument, "StoreStructElem src[0] must reference RWStructuredBuffer or RWTexture2D"));
            }
        }
    }

    if (mod.stage == GuestShaderStage::Vertex && !vs_wrote_sv_pos) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "Vertex shader IR never writes to SvPosition output"));
    }
    return {};
}

core::Result<std::string> ShaderTranslator::lower_ir_to_hlsl(
    const GuestShaderIrModule& mod) const noexcept {
    if (auto st = verify_ir(mod); !st.has_value()) {
        return std::unexpected(st.error());
    }

    try {
        std::ostringstream os;
        os << "// Auto-lowered from Project Zero GuestShaderIrModule (PZSH v1 -> HLSL SM 6.0)\n\n";

        // 1. Resource declarations
        for (std::size_t i = 0; i < mod.resources.size(); ++i) {
            const auto& r = mod.resources[i];
            switch (r.kind) {
                case IrResourceKind::ConstantBuffer: {
                    const std::uint32_t cnt = (std::max)(1u, r.stride_or_cbv_vec4_count);
                    os << "cbuffer PZ_CB_" << i << " : register(b" << r.shader_register
                       << ", space" << r.register_space << ") { float4 pz_cb_" << i << "[" << cnt << "]; };\n";
                    break;
                }
                case IrResourceKind::Texture2D:
                    os << "Texture2D<float4> pz_res_" << i << " : register(t" << r.shader_register
                       << ", space" << r.register_space << ");\n";
                    break;
                case IrResourceKind::Texture2DArray:
                    os << "Texture2DArray<float4> pz_res_" << i << " : register(t" << r.shader_register
                       << ", space" << r.register_space << ");\n";
                    break;
                case IrResourceKind::StructuredBuffer:
                    os << "StructuredBuffer<float4> pz_res_" << i << " : register(t" << r.shader_register
                       << ", space" << r.register_space << ");\n";
                    break;
                case IrResourceKind::ByteAddressBuffer:
                    os << "ByteAddressBuffer pz_res_" << i << " : register(t" << r.shader_register
                       << ", space" << r.register_space << ");\n";
                    break;
                case IrResourceKind::RWTexture2D:
                    os << "RWTexture2D<float4> pz_res_" << i << " : register(u" << r.shader_register
                       << ", space" << r.register_space << ");\n";
                    break;
                case IrResourceKind::RWStructuredBuffer:
                    os << "RWStructuredBuffer<float4> pz_res_" << i << " : register(u" << r.shader_register
                       << ", space" << r.register_space << ");\n";
                    break;
                case IrResourceKind::RWByteAddressBuffer:
                    os << "RWByteAddressBuffer pz_res_" << i << " : register(u" << r.shader_register
                       << ", space" << r.register_space << ");\n";
                    break;
                case IrResourceKind::Sampler:
                    os << "SamplerState pz_res_" << i << " : register(s" << r.shader_register
                       << ", space" << r.register_space << ");\n";
                    break;
            }
        }
        os << "\n";

        // 2. Stage signatures
        if (mod.stage == GuestShaderStage::Vertex || mod.stage == GuestShaderStage::Pixel) {
            os << "struct PZ_In {\n";
            if (mod.inputs.empty()) {
                os << "    uint dummy_vid : SV_VertexID;\n";
            } else {
                for (std::size_t i = 0; i < mod.inputs.size(); ++i) {
                    const auto& p = mod.inputs[i];
                    const bool is_int = (p.value_type == IrValueType::Uint4 || p.value_type == IrValueType::Int4);
                    os << "    ";
                    if (p.semantic == IrSemantic::SvVertexId || p.semantic == IrSemantic::SvInstanceId) {
                        os << "uint in_" << i << " : " << semantic_hlsl_name(p.semantic) << ";\n";
                    } else if (p.semantic == IrSemantic::SvIsFrontFace) {
                        os << "bool in_" << i << " : SV_IsFrontFace;\n";
                    } else if (p.semantic == IrSemantic::SvPosition) {
                        os << "float4 in_" << i << " : SV_Position;\n";
                    } else {
                        if (mod.stage == GuestShaderStage::Pixel) {
                            os << interp_prefix(p.interpolation, is_int);
                        }
                        os << value_type_hlsl(p.value_type) << " in_" << i << " : "
                           << semantic_hlsl_name(p.semantic) << p.semantic_index << ";\n";
                    }
                }
            }
            os << "};\n\n";

            os << "struct PZ_Out {\n";
            for (std::size_t i = 0; i < mod.outputs.size(); ++i) {
                const auto& p = mod.outputs[i];
                const bool is_int = (p.value_type == IrValueType::Uint4 || p.value_type == IrValueType::Int4);
                os << "    ";
                if (p.semantic == IrSemantic::SvPosition) {
                    os << "float4 out_" << i << " : SV_Position;\n";
                } else if (p.semantic == IrSemantic::SvDepth) {
                    os << "float out_" << i << " : SV_Depth;\n";
                } else if (p.semantic == IrSemantic::SvTarget) {
                    os << value_type_hlsl(p.value_type) << " out_" << i << " : SV_Target" << p.semantic_index << ";\n";
                } else {
                    if (mod.stage == GuestShaderStage::Vertex) {
                        os << interp_prefix(p.interpolation, is_int);
                    }
                    os << value_type_hlsl(p.value_type) << " out_" << i << " : "
                       << semantic_hlsl_name(p.semantic) << p.semantic_index << ";\n";
                }
            }
            os << "};\n\n";

            os << "PZ_Out " << mod.entry_name << "(PZ_In pz_in) {\n";
            os << "    PZ_Out pz_out = (PZ_Out)0;\n";
        } else {
            os << "[numthreads(" << mod.compute_threads_x << ", " << mod.compute_threads_y
               << ", " << mod.compute_threads_z << ")]\n";
            os << "void " << mod.entry_name
               << "(uint3 pz_dtid : SV_DispatchThreadID, uint3 pz_gtid : SV_GroupThreadID, uint3 pz_gid : SV_GroupID) {\n";
        }

        // 3. Temp registers (zero-initialized for -WX cleanliness)
        for (std::uint32_t t = 0; t < mod.num_temps; ++t) {
            os << "    float4 r" << t << " = float4(0.0f, 0.0f, 0.0f, 0.0f);\n";
        }

        // 4. Lower every IR instruction
        bool emitted_return = false;
        for (const auto& ins : mod.instructions) {
            auto s0 = [&]() { return emit_src_f4(mod, ins.src[0]); };
            auto s1 = [&]() { return emit_src_f4(mod, ins.src[1]); };
            auto s2 = [&]() { return emit_src_f4(mod, ins.src[2]); };

            std::string rhs;
            switch (ins.opcode) {
                case IrOpcode::Mov: rhs = s0(); break;
                case IrOpcode::Add: rhs = "(" + s0() + " + " + s1() + ")"; break;
                case IrOpcode::Sub: rhs = "(" + s0() + " - " + s1() + ")"; break;
                case IrOpcode::Mul: rhs = "(" + s0() + " * " + s1() + ")"; break;
                case IrOpcode::Mad: rhs = "(" + s0() + " * " + s1() + " + " + s2() + ")"; break;
                case IrOpcode::Div: rhs = "(" + s0() + " / " + s1() + ")"; break;
                case IrOpcode::Rcp: rhs = "rcp(" + s0() + ")"; break;
                case IrOpcode::Rsqrt: rhs = "rsqrt(" + s0() + ")"; break;
                case IrOpcode::Sqrt: rhs = "sqrt(" + s0() + ")"; break;
                case IrOpcode::Abs: rhs = "abs(" + s0() + ")"; break;
                case IrOpcode::Neg: rhs = "(-(" + s0() + "))"; break;
                case IrOpcode::Frac: rhs = "frac(" + s0() + ")"; break;
                case IrOpcode::Floor: rhs = "floor(" + s0() + ")"; break;
                case IrOpcode::Min: rhs = "min(" + s0() + ", " + s1() + ")"; break;
                case IrOpcode::Max: rhs = "max(" + s0() + ", " + s1() + ")"; break;
                case IrOpcode::Saturate: rhs = "saturate(" + s0() + ")"; break;
                case IrOpcode::Lerp: rhs = "lerp(" + s0() + ", " + s1() + ", " + s2() + ")"; break;
                case IrOpcode::Dp2: rhs = "float4(dot((" + s0() + ").xy, (" + s1() + ").xy).xxxx)"; break;
                case IrOpcode::Dp3: rhs = "float4(dot((" + s0() + ").xyz, (" + s1() + ").xyz).xxxx)"; break;
                case IrOpcode::Dp4: rhs = "float4(dot(" + s0() + ", " + s1() + ").xxxx)"; break;
                case IrOpcode::Sin: rhs = "sin(" + s0() + ")"; break;
                case IrOpcode::Cos: rhs = "cos(" + s0() + ")"; break;
                case IrOpcode::Pow: rhs = "pow(max(abs(" + s0() + "), 1e-6f), " + s1() + ")"; break;
                case IrOpcode::Exp2: rhs = "exp2(" + s0() + ")"; break;
                case IrOpcode::Log2: rhs = "log2(max(abs(" + s0() + "), 1e-6f))"; break;
                case IrOpcode::Ftoi: rhs = "asfloat(int4(" + s0() + "))"; break;
                case IrOpcode::Itof: rhs = "float4(asint(" + s0() + "))"; break;
                case IrOpcode::Utof: rhs = "float4(asuint(" + s0() + "))"; break;
                case IrOpcode::BitAnd: rhs = "asfloat(asuint(" + s0() + ") & asuint(" + s1() + "))"; break;
                case IrOpcode::BitOr: rhs = "asfloat(asuint(" + s0() + ") | asuint(" + s1() + "))"; break;
                case IrOpcode::BitXor: rhs = "asfloat(asuint(" + s0() + ") ^ asuint(" + s1() + "))"; break;
                case IrOpcode::ShiftLeft: rhs = "asfloat(asuint(" + s0() + ") << (asuint(" + s1() + ") & 31u))"; break;
                case IrOpcode::ShiftRightU32: rhs = "asfloat(asuint(" + s0() + ") >> (asuint(" + s1() + ") & 31u))"; break;
                case IrOpcode::CmpLt: rhs = "float4((" + s0() + " < " + s1() + ") ? 1.0f : 0.0f)"; break;
                case IrOpcode::CmpLe: rhs = "float4((" + s0() + " <= " + s1() + ") ? 1.0f : 0.0f)"; break;
                case IrOpcode::CmpEq: rhs = "float4((" + s0() + " == " + s1() + ") ? 1.0f : 0.0f)"; break;
                case IrOpcode::CmpGe: rhs = "float4((" + s0() + " >= " + s1() + ") ? 1.0f : 0.0f)"; break;
                case IrOpcode::Select: rhs = "((" + s0() + " != 0.0f) ? " + s1() + " : " + s2() + ")"; break;

                case IrOpcode::LoadCbvVec4:
                    rhs = "pz_cb_" + std::to_string(ins.src[0].index) + "[" + std::to_string(ins.aux_index) + "]";
                    break;
                case IrOpcode::SampleTex2D:
                    if (mod.resources[ins.src[0].index].kind == IrResourceKind::Texture2DArray) {
                        rhs = "pz_res_" + std::to_string(ins.src[0].index) + ".Sample(pz_res_" +
                              std::to_string(ins.aux_index) + ", (" + s1() + ").xyz)";
                    } else {
                        rhs = "pz_res_" + std::to_string(ins.src[0].index) + ".Sample(pz_res_" +
                              std::to_string(ins.aux_index) + ", (" + s1() + ").xy)";
                    }
                    break;
                case IrOpcode::SampleTex2DLevel:
                    if (mod.resources[ins.src[0].index].kind == IrResourceKind::Texture2DArray) {
                        rhs = "pz_res_" + std::to_string(ins.src[0].index) + ".SampleLevel(pz_res_" +
                              std::to_string(ins.aux_index) + ", (" + s1() + ").xyz, (" + s2() + ").x)";
                    } else {
                        rhs = "pz_res_" + std::to_string(ins.src[0].index) + ".SampleLevel(pz_res_" +
                              std::to_string(ins.aux_index) + ", (" + s1() + ").xy, (" + s2() + ").x)";
                    }
                    break;
                case IrOpcode::LoadTex2D:
                    if (mod.resources[ins.src[0].index].kind == IrResourceKind::RWTexture2D) {
                        rhs = "pz_res_" + std::to_string(ins.src[0].index) +
                              "[uint2((uint)(" + s1() + ").x, (uint)(" + s1() + ").y)]";
                    } else {
                        rhs = "pz_res_" + std::to_string(ins.src[0].index) +
                              ".Load(int3((int)(" + s1() + ").x, (int)(" + s1() + ").y, (int)(" + s1() + ").z))";
                    }
                    break;
                case IrOpcode::LoadByteBuffer4:
                    rhs = "asfloat(pz_res_" + std::to_string(ins.src[0].index) + ".Load4((uint)(" + s1() + ").x))";
                    break;
                case IrOpcode::StoreByteBuffer4:
                    os << "    pz_res_" << ins.src[0].index << ".Store4((uint)(" << s1()
                       << ").x, asuint(" << s2() << "));\n";
                    continue;
                case IrOpcode::LoadStructElem:
                    rhs = "pz_res_" + std::to_string(ins.src[0].index) + "[(uint)(" + s1() + ").x]";
                    break;
                case IrOpcode::StoreStructElem:
                    if (mod.resources[ins.src[0].index].kind == IrResourceKind::RWTexture2D) {
                        os << "    pz_res_" << ins.src[0].index << "[uint2((uint)(" << s1()
                           << ").x, (uint)(" << s1() << ").y)] = " << s2() << ";\n";
                    } else {
                        os << "    pz_res_" << ins.src[0].index << "[(uint)(" << s1()
                           << ").x] = " << s2() << ";\n";
                    }
                    continue;
                case IrOpcode::AtomicAddU32:
                    os << "    { uint pz_atm_orig = 0u; pz_res_" << ins.src[0].index
                       << ".InterlockedAdd((uint)(" << s1() << ").x, (uint)(" << s2()
                       << ").x, pz_atm_orig);";
                    if (ins.dst.kind != IrOperandKind::Unused) {
                        os << " " << emit_dst_assign(mod, ins.dst, ins.write_mask,
                                                     "float4((float)pz_atm_orig, 0.0f, 0.0f, 0.0f)");
                    }
                    os << " }\n";
                    continue;
                case IrOpcode::DiscardIfNegative:
                    os << "    if ((" << s0() << ").x < 0.0f) { discard; }\n";
                    continue;
                case IrOpcode::GroupBarrierWithSync:
                    os << "    GroupMemoryBarrierWithGroupSync();\n";
                    continue;
                case IrOpcode::Return:
                    if (mod.stage == GuestShaderStage::Compute) {
                        os << "    return;\n";
                    } else {
                        os << "    return pz_out;\n";
                    }
                    emitted_return = true;
                    continue;
                default:
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::UnsupportedFeature, "unsupported IR opcode during lowering"));
            }

            const std::string stmt = emit_dst_assign(mod, ins.dst, ins.write_mask, rhs);
            if (!stmt.empty()) {
                os << "    " << stmt << "\n";
            }
        }

        if (!emitted_return && mod.stage != GuestShaderStage::Compute) {
            os << "    return pz_out;\n";
        }
        os << "}\n";
        return os.str();
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "out of memory lowering GuestShaderIrModule to HLSL"));
    }
}

core::Result<std::vector<std::byte>> ShaderTranslator::compile_hlsl_in_process(
    std::string_view hlsl_source,
    GuestShaderStage stage,
    std::string_view entry_point,
    std::uint32_t shader_model_minor) noexcept {
    if (!impl_ || !impl_->dxc_loaded) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "in-process DXC compiler is not loaded"));
    }
    if (shader_model_minor > 7u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::UnsupportedFeature,
            "unsupported DXC Shader Model 6.x minor version (supported: 6.0..6.7)"));
    }
    std::wstring target_profile;
    try {
        const wchar_t* prefix = nullptr;
        switch (stage) {
            case GuestShaderStage::Vertex: prefix = L"vs_6_"; break;
            case GuestShaderStage::Pixel: prefix = L"ps_6_"; break;
            case GuestShaderStage::Compute: prefix = L"cs_6_"; break;
            default:
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::UnsupportedFeature, "unsupported shader stage for DXC SM 6.x compile"));
        }
        target_profile = std::wstring(prefix) + std::to_wstring(shader_model_minor);
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to format DXC target profile"));
    }

    auto& dxc = InProcessDxcRuntime::instance();
    if (!dxc.ensure_loaded() || dxc.create_instance == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::UnsupportedFeature, "dxcompiler.dll DxcCreateInstance unavailable"));
    }

    try {
        ComPtr<IDxcCompiler3> compiler;
        HRESULT hr = dxc.create_instance(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler));
        if (FAILED(hr) || !compiler) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "DxcCreateInstance(CLSID_DxcCompiler) failed",
                static_cast<std::uint32_t>(hr)));
        }

        std::wstring entry_w(entry_point.begin(), entry_point.end());
        std::vector<LPCWSTR> args = {
            L"-E", entry_w.c_str(),
            L"-T", target_profile.c_str(),
            L"-WX",
            L"-Ges",
            L"-O3",
        };
        if (shader_model_minor == 0u) {
            args.push_back(L"-Qstrip_reflect");
        }

        DxcBuffer src_buf{};
        src_buf.Ptr = hlsl_source.data();
        src_buf.Size = hlsl_source.size();
        src_buf.Encoding = DXC_CP_UTF8;

        ComPtr<IDxcResult> result;
        hr = compiler->Compile(
            &src_buf,
            args.data(),
            static_cast<UINT32>(args.size()),
            nullptr,
            IID_PPV_ARGS(&result));
        if (FAILED(hr) || !result) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "IDxcCompiler3::Compile call failed",
                static_cast<std::uint32_t>(hr)));
        }

        HRESULT compile_hr = E_FAIL;
        (void)result->GetStatus(&compile_hr);
        if (FAILED(compile_hr)) {
            ComPtr<IDxcBlobUtf8> err_blob;
            std::string err_msg = "DXC SM 6.0 compilation failed";
            if (SUCCEEDED(result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&err_blob), nullptr)) &&
                err_blob && err_blob->GetStringLength() > 0) {
                err_msg.append(": ");
                err_msg.append(err_blob->GetStringPointer(), err_blob->GetStringLength());
            }
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                err_msg,
                static_cast<std::uint32_t>(compile_hr)));
        }

        ComPtr<IDxcBlob> obj_blob;
        hr = result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&obj_blob), nullptr);
        if (FAILED(hr) || !obj_blob || obj_blob->GetBufferSize() == 0) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "IDxcResult did not produce DXIL object blob",
                static_cast<std::uint32_t>(hr)));
        }

        std::vector<std::byte> dxil(obj_blob->GetBufferSize());
        std::memcpy(dxil.data(), obj_blob->GetBufferPointer(), dxil.size());
        if (!verify_dxil_container(dxil)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "compiled DXIL container failed DXBC/DXIL signature verification"));
        }
        return dxil;
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "exception during in-process DXC compile"));
    }
}

core::Result<TranslatedShaderArtifact> ShaderTranslator::translate_module(
    const GuestShaderIrModule& mod) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "ShaderTranslator is not initialized"));
    }
    if (auto st = verify_ir(mod); !st.has_value()) {
        impl_->translations_failed.fetch_add(1, std::memory_order_relaxed);
        return std::unexpected(st.error());
    }

    const IrCacheKey key = compute_module_hash(mod);
    {
        std::shared_lock lock(impl_->cache_mutex);
        const auto it = impl_->cache.find(key);
        if (it != impl_->cache.end()) {
            impl_->cache_hits.fetch_add(1, std::memory_order_relaxed);
            try {
                TranslatedShaderArtifact copy = it->second;
                copy.cache_hit = true;
                return copy;
            } catch (...) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::OutOfMemory, "failed to copy cached shader artifact"));
            }
        }
    }

    // Cache miss — compile strictly OUTSIDE cache_mutex (Lock Level 0.46 invariant)!
    impl_->cache_misses.fetch_add(1, std::memory_order_relaxed);
    const auto t0 = core::MonotonicClock::now();
    auto hlsl_r = lower_ir_to_hlsl(mod);
    if (!hlsl_r.has_value()) {
        impl_->translations_failed.fetch_add(1, std::memory_order_relaxed);
        return std::unexpected(hlsl_r.error());
    }
    auto dxil_r = compile_hlsl_in_process(*hlsl_r, mod.stage, mod.entry_name);
    if (!dxil_r.has_value()) {
        impl_->translations_failed.fetch_add(1, std::memory_order_relaxed);
        return std::unexpected(dxil_r.error());
    }
    const std::uint64_t compile_ns = core::elapsed_between(t0, core::MonotonicClock::now()).nanoseconds;
    impl_->total_compile_time_ns.fetch_add(compile_ns, std::memory_order_relaxed);

    try {
        TranslatedShaderArtifact art{};
        art.dxil_bytes = std::move(*dxil_r);
        art.hlsl_debug_source = std::move(*hlsl_r);
        art.reflection = extract_reflection(mod, key);
        art.compile_time_ns = compile_ns;
        art.cache_hit = false;

        {
            std::unique_lock lock(impl_->cache_mutex);
            impl_->cache.emplace(key, art);
        }
        return art;
    } catch (...) {
        impl_->translations_failed.fetch_add(1, std::memory_order_relaxed);
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to store translated shader artifact"));
    }
}

core::Result<TranslatedShaderArtifact> ShaderTranslator::translate_pzsh_binary(
    std::span<const std::byte> pzsh_bytes) noexcept {
    auto mod_r = GuestShaderIrModule::deserialize(pzsh_bytes);
    if (!mod_r.has_value()) {
        if (impl_) {
            impl_->translations_failed.fetch_add(1, std::memory_order_relaxed);
        }
        return std::unexpected(mod_r.error());
    }
    return translate_module(*mod_r);
}

bool ShaderTranslator::is_dxc_loaded() const noexcept {
    return impl_ && impl_->dxc_loaded;
}

ShaderTranslatorMetrics ShaderTranslator::metrics() const noexcept {
    ShaderTranslatorMetrics m{};
    if (!impl_) {
        return m;
    }
    m.cache_hits = impl_->cache_hits.load(std::memory_order_relaxed);
    m.cache_misses = impl_->cache_misses.load(std::memory_order_relaxed);
    m.translations_failed = impl_->translations_failed.load(std::memory_order_relaxed);
    m.unsupported_rejections = impl_->unsupported_rejections.load(std::memory_order_relaxed);
    m.total_compile_time_ns = impl_->total_compile_time_ns.load(std::memory_order_relaxed);
    m.in_process_dxc_loaded = impl_->dxc_loaded;
    {
        std::shared_lock lock(impl_->cache_mutex);
        m.cached_entries = impl_->cache.size();
    }
    m.contention = impl_->cache_mutex.snapshot();
    return m;
}

void ShaderTranslator::clear_cache() noexcept {
    if (!impl_) {
        return;
    }
    std::unique_lock lock(impl_->cache_mutex);
    impl_->cache.clear();
}

// =============================================================================
// PipelineReconstructor (ADR-037)
// =============================================================================

namespace {

[[nodiscard]] std::uint32_t dxgi_format_for_ir_type(IrValueType t) noexcept {
    switch (t) {
        case IrValueType::Float4: return 2u;   // DXGI_FORMAT_R32G32B32A32_FLOAT
        case IrValueType::Uint4: return 3u;    // DXGI_FORMAT_R32G32B32A32_UINT
        case IrValueType::Int4: return 4u;     // DXGI_FORMAT_R32G32B32A32_SINT
        case IrValueType::Float: return 41u;   // DXGI_FORMAT_R32_FLOAT
    }
    return 2u;
}

struct MergedBinding {
    RootParamKind kind{RootParamKind::Cbv};
    std::uint32_t shader_register{0};
    std::uint32_t register_space{0};
    ShaderVisibility visibility{ShaderVisibility::All};
};

void append_stage_resources(
    const std::vector<IrResourceDecl>& resources,
    ShaderVisibility stage_vis,
    std::vector<MergedBinding>& bindings,
    std::vector<StaticSamplerDesc>& samplers) {
    for (const auto& r : resources) {
        if (r.kind == IrResourceKind::Sampler) {
            bool found = false;
            for (auto& s : samplers) {
                if (s.shader_register == r.shader_register && s.register_space == r.register_space) {
                    if (s.visibility != stage_vis) {
                        s.visibility = ShaderVisibility::All;
                    }
                    found = true;
                    break;
                }
            }
            if (!found) {
                samplers.push_back(StaticSamplerDesc{
                    .shader_register = r.shader_register,
                    .register_space = r.register_space,
                    .linear_filter = true,
                    .anisotropic = false,
                    .max_anisotropy = 1u,
                    .clamp_address = false,
                    .visibility = stage_vis,
                });
            }
            continue;
        }

        RootParamKind rpk = RootParamKind::Cbv;
        switch (r.kind) {
            case IrResourceKind::ConstantBuffer: rpk = RootParamKind::Cbv; break;
            case IrResourceKind::Texture2D:
            case IrResourceKind::Texture2DArray:
            case IrResourceKind::StructuredBuffer:
            case IrResourceKind::ByteAddressBuffer:
                rpk = RootParamKind::DescriptorTableSrv;
                break;
            case IrResourceKind::RWTexture2D:
            case IrResourceKind::RWStructuredBuffer:
            case IrResourceKind::RWByteAddressBuffer:
                rpk = RootParamKind::DescriptorTableUav;
                break;
            case IrResourceKind::Sampler:
                break;
        }

        bool merged = false;
        for (auto& b : bindings) {
            if (b.kind == rpk && b.shader_register == r.shader_register &&
                b.register_space == r.register_space) {
                if (b.visibility != stage_vis) {
                    b.visibility = ShaderVisibility::All;
                }
                merged = true;
                break;
            }
        }
        if (!merged) {
            bindings.push_back(MergedBinding{rpk, r.shader_register, r.register_space, stage_vis});
        }
    }
}

void sort_and_fill_root_sig(
    std::vector<MergedBinding>& bindings,
    std::vector<StaticSamplerDesc>& samplers,
    RootSignatureDesc& out_rs) {
    auto rank = [](RootParamKind k) noexcept -> int {
        if (k == RootParamKind::Cbv) return 0;
        if (k == RootParamKind::DescriptorTableSrv) return 1;
        if (k == RootParamKind::DescriptorTableUav) return 2;
        return 3;
    };
    std::sort(bindings.begin(), bindings.end(), [&](const MergedBinding& a, const MergedBinding& b) {
        if (rank(a.kind) != rank(b.kind)) return rank(a.kind) < rank(b.kind);
        if (a.register_space != b.register_space) return a.register_space < b.register_space;
        return a.shader_register < b.shader_register;
    });
    for (const auto& b : bindings) {
        out_rs.params.push_back(RootParamDesc{
            .kind = b.kind,
            .shader_register = b.shader_register,
            .register_space = b.register_space,
            .count = 1u,
            .visibility = b.visibility,
        });
    }
    out_rs.static_samplers = std::move(samplers);
}

}  // namespace

core::Result<ReconstructedGraphicsPipeline> PipelineReconstructor::reconstruct_graphics(
    const TranslatedShaderArtifact& vs,
    const TranslatedShaderArtifact& ps,
    const GuestRenderStateDesc& state) noexcept {
    if (vs.reflection.stage != GuestShaderStage::Vertex ||
        ps.reflection.stage != GuestShaderStage::Pixel ||
        vs.dxil_bytes.empty() || ps.dxil_bytes.empty()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "PipelineReconstructor::reconstruct_graphics requires compiled Vertex and Pixel artifacts"));
    }

    // Verify VS outputs cover every non-system PS input!
    for (const auto& ps_in : ps.reflection.inputs) {
        if (is_system_semantic(ps_in.semantic)) {
            continue;
        }
        bool matched = false;
        for (const auto& vs_out : vs.reflection.outputs) {
            if (vs_out.semantic == ps_in.semantic && vs_out.semantic_index == ps_in.semantic_index) {
                matched = true;
                break;
            }
        }
        if (!matched) {
            core::CompatibilityDiagnostics::instance().record(
                core::DiagnosticCategory::UnsupportedShaderConstruct,
                core::ErrorCategory::InvalidArgument,
                "pz_graphics::PipelineReconstructor",
                "VS->PS signature mismatch: PS input semantic not produced by VS outputs",
                static_cast<std::uint64_t>(ps_in.semantic));
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "VS->PS signature mismatch: PS input semantic not produced by VS"));
        }
    }

    // Verify PS SV_TargetN outputs fit bound RTV formats
    for (std::uint32_t rt = 0; rt < 8u; ++rt) {
        if ((ps.reflection.rtv_output_mask & (1u << rt)) != 0u) {
            if (rt >= state.num_render_targets || state.rtv_formats[rt] == 0u) {
                core::CompatibilityDiagnostics::instance().record(
                    core::DiagnosticCategory::UnsupportedGraphicsCommandOrState,
                    core::ErrorCategory::InvalidArgument,
                    "pz_graphics::PipelineReconstructor",
                    "PS writes SV_Target slot without a matching bound RTV format",
                    rt);
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument,
                    "PS writes SV_Target slot without a matching bound RTV format"));
            }
        }
    }

    try {
        ReconstructedGraphicsPipeline out{};
        out.root_signature_desc.allow_input_assembler = true;
        out.root_signature_desc.debug_name = state.debug_name.empty() ? "PZ_Reconstructed_GfxRS" : (state.debug_name + "_RS");

        std::vector<MergedBinding> bindings;
        std::vector<StaticSamplerDesc> samplers;
        append_stage_resources(vs.reflection.resources, ShaderVisibility::Vertex, bindings, samplers);
        append_stage_resources(ps.reflection.resources, ShaderVisibility::Pixel, bindings, samplers);
        if (!state.static_samplers.empty()) {
            samplers = state.static_samplers;
        }
        sort_and_fill_root_sig(bindings, samplers, out.root_signature_desc);

        auto& pd = out.pipeline_desc;
        pd.kind = PipelineKind::Graphics;
        pd.vs_dxil = vs.dxil_bytes;
        pd.ps_dxil = ps.dxil_bytes;
        if (!state.input_layout.empty()) {
            pd.input_layout = state.input_layout;
        } else {
            std::uint32_t offset = 0;
            for (const auto& inp : vs.reflection.inputs) {
                if (is_system_semantic(inp.semantic)) {
                    continue;
                }
                pd.input_layout.push_back(InputElementDesc{
                    .semantic_name = std::string(semantic_hlsl_name(inp.semantic)),
                    .semantic_index = inp.semantic_index,
                    .dxgi_format = dxgi_format_for_ir_type(inp.value_type),
                    .input_slot = 0u,
                    .aligned_byte_offset = offset,
                    .per_instance = false,
                    .instance_step_rate = 0u,
                });
                offset += (inp.value_type == IrValueType::Float) ? 4u : 16u;
            }
        }
        pd.rtv_formats = state.rtv_formats;
        pd.num_render_targets = state.num_render_targets;
        pd.dsv_format = state.dsv_format;
        pd.depth_enable = state.depth_enable;
        pd.depth_write = state.depth_write;
        pd.depth_func = state.depth_func;
        pd.stencil_enable = state.stencil_enable;
        pd.stencil_read_mask = state.stencil_read_mask;
        pd.stencil_write_mask = state.stencil_write_mask;
        pd.front_stencil = state.front_stencil;
        pd.back_stencil = state.back_stencil;
        pd.blend_enable = state.blend_enable;
        pd.independent_blend_enable = state.independent_blend_enable;
        pd.rt_blends = state.rt_blends;
        pd.cull_mode = state.cull_mode;
        pd.wireframe = state.wireframe;
        pd.front_counter_clockwise = state.front_counter_clockwise;
        pd.depth_bias = state.depth_bias;
        pd.slope_scaled_depth_bias = state.slope_scaled_depth_bias;
        pd.depth_bias_clamp = state.depth_bias_clamp;
        pd.primitive_topology_type = state.primitive_topology_type;
        pd.debug_name = state.debug_name;
        return out;
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "out of memory reconstructing graphics pipeline"));
    }
}

core::Result<ReconstructedComputePipeline> PipelineReconstructor::reconstruct_compute(
    const TranslatedShaderArtifact& cs,
    std::string_view debug_name) noexcept {
    if (cs.reflection.stage != GuestShaderStage::Compute || cs.dxil_bytes.empty()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "PipelineReconstructor::reconstruct_compute requires a compiled Compute artifact"));
    }

    try {
        ReconstructedComputePipeline out{};
        out.root_signature_desc.allow_input_assembler = false;
        out.root_signature_desc.debug_name = debug_name.empty() ? "PZ_Reconstructed_CmpRS" : (std::string(debug_name) + "_RS");

        std::vector<MergedBinding> bindings;
        std::vector<StaticSamplerDesc> samplers;
        append_stage_resources(cs.reflection.resources, ShaderVisibility::All, bindings, samplers);
        sort_and_fill_root_sig(bindings, samplers, out.root_signature_desc);

        out.pipeline_desc.kind = PipelineKind::Compute;
        out.pipeline_desc.cs_dxil = cs.dxil_bytes;
        out.pipeline_desc.debug_name = std::string(debug_name);
        return out;
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "out of memory reconstructing compute pipeline"));
    }
}

}  // namespace pz::graphics
