// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <utility>
#include <vector>

#ifdef PZ_HAS_ZLIB
#include <zlib.h>
#endif

#include "pz/graphics/console_shader.hpp"
#include "pz/graphics/dxil_ingestion.hpp"

namespace pz::graphics::tests {
namespace {

using Bytes = std::vector<std::byte>;

std::uint32_t rd32(const Bytes& b, std::size_t at) {
    std::uint32_t v = 0;
    std::memcpy(&v, b.data() + at, 4);
    return v;
}
void wr32(Bytes& b, std::uint32_t v) {
    const auto* p = reinterpret_cast<const std::byte*>(&v);
    b.insert(b.end(), p, p + 4);
}
void wr64(Bytes& b, std::uint64_t v) {
    const auto* p = reinterpret_cast<const std::byte*>(&v);
    b.insert(b.end(), p, p + 8);
}
void pad4(Bytes& b) { b.resize((b.size() + 3u) & ~std::size_t{3u}, std::byte{0}); }
void set64(Bytes& b, std::size_t at, std::uint64_t v) { std::memcpy(b.data() + at, &v, 8); }
void set32(Bytes& b, std::size_t at, std::uint32_t v) { std::memcpy(b.data() + at, &v, 4); }

Bytes load_original() {
    const auto path = std::filesystem::path(PZ_EXTERNAL_ASSETS_DIR) / "shaders" / "m9_external_bindless_sm66_ps.dxil";
    std::ifstream f(path, std::ios::binary);
    Bytes out;
    if (!f) {
        return out;
    }
    const std::vector<char> raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    out.resize(raw.size());
    std::memcpy(out.data(), raw.data(), raw.size());
    return out;
}

struct SplitContainer {
    Bytes digest;
    std::uint32_t version{0};
    std::vector<std::pair<std::uint32_t, Bytes>> parts;
};

SplitContainer split(const Bytes& c) {
    SplitContainer s;
    s.digest.assign(c.begin() + 4, c.begin() + 20);
    s.version = rd32(c, 0x14);
    const std::uint32_t count = rd32(c, 0x1C);
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint32_t off = rd32(c, 0x20 + 4 * i);
        const std::uint32_t size = rd32(c, off + 4);
        s.parts.emplace_back(rd32(c, off), Bytes(c.begin() + off + 8, c.begin() + off + 8 + size));
    }
    return s;
}

Bytes join(const SplitContainer& s) {
    Bytes out;
    const char magic[4] = {'D', 'X', 'B', 'C'};
    out.insert(out.end(), reinterpret_cast<const std::byte*>(magic), reinterpret_cast<const std::byte*>(magic) + 4);
    out.insert(out.end(), s.digest.begin(), s.digest.end());
    wr32(out, s.version);
    std::size_t total = 0x20 + 4 * s.parts.size();
    for (const auto& p : s.parts) {
        total += 8 + p.second.size();
    }
    wr32(out, static_cast<std::uint32_t>(total));
    wr32(out, static_cast<std::uint32_t>(s.parts.size()));
    std::size_t off = 0x20 + 4 * s.parts.size();
    for (const auto& p : s.parts) {
        wr32(out, static_cast<std::uint32_t>(off));
        off += 8 + p.second.size();
    }
    for (const auto& p : s.parts) {
        wr32(out, p.first);
        wr32(out, static_cast<std::uint32_t>(p.second.size()));
        out.insert(out.end(), p.second.begin(), p.second.end());
    }
    return out;
}

constexpr std::uint32_t kDxil = 0x4C495844u;  // "DXIL"

Bytes original_bitcode(const Bytes& orig) {
    const auto s = split(orig);
    for (const auto& p : s.parts) {
        if (p.first == kDxil) {
            const std::uint32_t off = rd32(p.second, 16);
            const std::uint32_t len = rd32(p.second, 20);
            return Bytes(p.second.begin() + 8 + off, p.second.begin() + 8 + off + len);
        }
    }
    return {};
}

// Synthetic unpacked "FSSM" blob (ReVIctory native.rs layout): one PS record, one used CBV at a
// register the shader certainly does not bind (77), and one used SRV at register 0.
Bytes make_fssm() {
    Bytes payload;
    wr64(payload, 6);  // graphics slot count
    for (int i = 0; i < 12; ++i) {
        wr64(payload, 0xDEADBEEFDEADBEEFULL);  // slots 0x08..0x60+8
    }
    const std::size_t record_at = payload.size();
    set64(payload, 0x30, record_at);  // PS slot
    payload.resize(record_at + 0x54, std::byte{0});
    const std::size_t code_at = payload.size();
    wr32(payload, 0xBF810000u);  // a code dword (opaque here)
    const std::size_t layout_at = payload.size();
    wr32(payload, 1); wr32(payload, 0); wr32(payload, 2); wr32(payload, 0);
    wr32(payload, 0);  // u8 user data, u8 slot, u16 0
    const std::size_t used_at = payload.size();
    for (int i = 0; i < 2; ++i) {
        Bytes e;
        e.push_back(i == 0 ? std::byte{2} : std::byte{0});  // type: CBV, SRV
        e.push_back(std::byte{0});
        e.push_back(std::byte{0});
        e.push_back(std::byte{0});
        wr32(e, 0);
        wr32(e, i == 0 ? 77u : 0u);  // lower bound
        wr32(e, 1);
        e.resize(20, std::byte{0});
        payload.insert(payload.end(), e.begin(), e.end());
    }
    set64(payload, record_at + 0x00, code_at);
    set64(payload, record_at + 0x08, 4);
    set32(payload, record_at + 0x14, 0);  // wave64
    set64(payload, record_at + 0x28, layout_at);
    set64(payload, record_at + 0x30, used_at);
    set32(payload, record_at + 0x38, 1);
    set32(payload, record_at + 0x3C, 2);

    Bytes fssm;
    const char magic[4] = {'F', 'S', 'S', 'M'};
    fssm.insert(fssm.end(), reinterpret_cast<const std::byte*>(magic), reinterpret_cast<const std::byte*>(magic) + 4);
    wr32(fssm, 0x101);
    wr64(fssm, payload.size());
    fssm.insert(fssm.end(), payload.begin(), payload.end());
    return fssm;
}

struct ConsoleBuild {
    Bytes container;
    Bytes xbop;
    Bytes bitcode;
};

// Wraps the original DXIL part into the console layout: XDAT index after the program header, the
// bitcode moved after it, blobs after the bitcode (compiler options, unpacked FSSM, a packed-looking
// XBCH stub, a 16-byte hash blob). `extra_digest` overrides the digest field when non-empty.
ConsoleBuild make_console(const Bytes& orig, bool with_fssm = true, const Bytes& extra_digest = {}) {
    auto s = split(orig);
    ConsoleBuild out;
    out.bitcode = original_bitcode(orig);
    out.xbop = {std::byte{'x'}, std::byte{'b'}, std::byte{'o'}, std::byte{'p'}, std::byte{1}, std::byte{0},
                std::byte{0}, std::byte{0}};
    Bytes fssm = make_fssm();
    Bytes xbch = {std::byte{'X'}, std::byte{'B'}, std::byte{'C'}, std::byte{'H'}, std::byte{3}, std::byte{0},
                  std::byte{0}, std::byte{0}};
    Bytes hash16(16, std::byte{0x5A});

    const std::uint32_t entries = with_fssm ? 4u : 2u;
    const std::size_t index_end = 0x18 + 12 + 12 * entries;
    const std::size_t bitcode_at = index_end;
    const std::size_t xbop_at = (bitcode_at + out.bitcode.size() + 3u) & ~std::size_t{3u};
    const std::size_t fssm_at = xbop_at + out.xbop.size();
    const std::size_t xbch_at = fssm_at + fssm.size();
    const std::size_t hash_at = xbch_at + xbch.size();

    Bytes dxil_orig;
    for (auto& p : s.parts) {
        if (p.first == kDxil) {
            dxil_orig = p.second;
        }
    }
    Bytes part;
    wr32(part, rd32(dxil_orig, 0));  // program version
    wr32(part, 0);                   // size, patched below
    wr32(part, kDxil);
    wr32(part, rd32(dxil_orig, 12));
    wr32(part, static_cast<std::uint32_t>(bitcode_at - 8));
    wr32(part, static_cast<std::uint32_t>(out.bitcode.size()));
    const char xdat[4] = {'X', 'D', 'A', 'T'};
    part.insert(part.end(), reinterpret_cast<const std::byte*>(xdat), reinterpret_cast<const std::byte*>(xdat) + 4);
    wr32(part, entries);
    wr32(part, 0x24);
    auto entry = [&](std::uint32_t kind, std::size_t off, std::size_t size) {
        wr32(part, kind);
        wr32(part, static_cast<std::uint32_t>(off));
        wr32(part, static_cast<std::uint32_t>(size));
    };
    entry(0x0A, xbop_at, out.xbop.size());
    if (with_fssm) {
        entry(0x0C, fssm_at, fssm.size());
        entry(0x0D, xbch_at, xbch.size());
    }
    entry(0x10, hash_at, hash16.size());
    part.insert(part.end(), out.bitcode.begin(), out.bitcode.end());
    pad4(part);
    part.insert(part.end(), out.xbop.begin(), out.xbop.end());
    part.insert(part.end(), fssm.begin(), fssm.end());
    part.insert(part.end(), xbch.begin(), xbch.end());
    part.insert(part.end(), hash16.begin(), hash16.end());
    pad4(part);
    set32(part, 4, static_cast<std::uint32_t>(part.size() / 4));
    for (auto& p : s.parts) {
        if (p.first == kDxil) {
            p.second = part;
        }
    }
    if (!extra_digest.empty()) {
        s.digest = extra_digest;
    }
    out.container = join(s);
    return out;
}

// ---- Synthetic packed (XBCH) blobs and generic console containers (increment: inflate + signing) ----
#ifdef PZ_HAS_ZLIB  // helpers for the zlib-packed (XBCH) tests below
using UsedList = std::vector<std::pair<std::uint8_t, std::uint32_t>>;  // {class 0 SRV/1 sampler/2 CBV/3 UAV, register}

Bytes make_fssm_with(const UsedList& used_list) {
    Bytes payload;
    wr64(payload, 6);
    for (int i = 0; i < 12; ++i) {
        wr64(payload, 0xDEADBEEFDEADBEEFULL);
    }
    const std::size_t record_at = payload.size();
    set64(payload, 0x30, record_at);
    payload.resize(record_at + 0x54, std::byte{0});
    const std::size_t code_at = payload.size();
    wr32(payload, 0xBF810000u);
    const std::size_t layout_at = payload.size();
    wr32(payload, 1); wr32(payload, 0); wr32(payload, 2); wr32(payload, 0);
    wr32(payload, 0);
    const std::size_t used_at = payload.size();
    for (const auto& u : used_list) {
        Bytes e;
        e.push_back(static_cast<std::byte>(u.first));
        e.resize(4, std::byte{0});
        wr32(e, 0);
        wr32(e, u.second);
        wr32(e, 1);
        e.resize(20, std::byte{0});
        payload.insert(payload.end(), e.begin(), e.end());
    }
    set64(payload, record_at + 0x00, code_at);
    set64(payload, record_at + 0x08, 4);
    set32(payload, record_at + 0x14, 0);
    set64(payload, record_at + 0x28, layout_at);
    set64(payload, record_at + 0x30, used_at);
    set32(payload, record_at + 0x38, 1);
    set32(payload, record_at + 0x3C, static_cast<std::uint32_t>(used_list.size()));
    Bytes fssm;
    const char magic[4] = {'F', 'S', 'S', 'M'};
    fssm.insert(fssm.end(), reinterpret_cast<const std::byte*>(magic), reinterpret_cast<const std::byte*>(magic) + 4);
    wr32(fssm, 0x101);
    wr64(fssm, payload.size());
    fssm.insert(fssm.end(), payload.begin(), payload.end());
    return fssm;
}

// "XBCH" wrapper around an already built zlib stream; sizes are explicit so tests can lie.
Bytes xbch_wrap(const Bytes& stream, std::uint64_t packed, std::uint64_t unpacked, std::uint32_t version = 3) {
    Bytes b = {std::byte{'X'}, std::byte{'B'}, std::byte{'C'}, std::byte{'H'}};
    wr32(b, version);
    wr64(b, packed);
    wr64(b, unpacked);
    b.insert(b.end(), stream.begin(), stream.end());
    return b;
}

Bytes zlib_stream(const Bytes& plain) {
    uLongf n = compressBound(static_cast<uLong>(plain.size()));
    Bytes out(n);
    const int rc = compress2(reinterpret_cast<Bytef*>(out.data()), &n,
                             reinterpret_cast<const Bytef*>(plain.data()), static_cast<uLong>(plain.size()), 6);
    EXPECT_EQ(rc, Z_OK);
    out.resize(n);
    return out;
}
Bytes make_xbch(const Bytes& plain) {
    const Bytes s = zlib_stream(plain);
    return xbch_wrap(s, s.size(), plain.size());
}

// Console container whose XDAT index lists exactly `blobs` (kind, bytes) after the bitcode.
Bytes make_console_blobs(const Bytes& orig, const std::vector<std::pair<std::uint32_t, Bytes>>& blobs,
                         const Bytes& digest = {}) {
    auto s = split(orig);
    const Bytes bitcode = original_bitcode(orig);
    const std::size_t entries = blobs.size();
    const std::size_t bitcode_at = 0x18 + 12 + 12 * entries;
    std::size_t at = (bitcode_at + bitcode.size() + 3u) & ~std::size_t{3u};
    Bytes dxil_orig;
    for (auto& p : s.parts) {
        if (p.first == kDxil) {
            dxil_orig = p.second;
        }
    }
    Bytes part;
    wr32(part, rd32(dxil_orig, 0));
    wr32(part, 0);
    wr32(part, kDxil);
    wr32(part, rd32(dxil_orig, 12));
    wr32(part, static_cast<std::uint32_t>(bitcode_at - 8));
    wr32(part, static_cast<std::uint32_t>(bitcode.size()));
    const char xdat[4] = {'X', 'D', 'A', 'T'};
    part.insert(part.end(), reinterpret_cast<const std::byte*>(xdat), reinterpret_cast<const std::byte*>(xdat) + 4);
    wr32(part, static_cast<std::uint32_t>(entries));
    wr32(part, 0x24);
    std::vector<std::size_t> offsets;
    for (const auto& b : blobs) {
        offsets.push_back(at);
        wr32(part, b.first);
        wr32(part, static_cast<std::uint32_t>(at));
        wr32(part, static_cast<std::uint32_t>(b.second.size()));
        at += b.second.size();
    }
    part.insert(part.end(), bitcode.begin(), bitcode.end());
    pad4(part);
    for (const auto& b : blobs) {
        part.insert(part.end(), b.second.begin(), b.second.end());
    }
    pad4(part);
    set32(part, 4, static_cast<std::uint32_t>(part.size() / 4));
    for (auto& p : s.parts) {
        if (p.first == kDxil) {
            p.second = part;
        }
    }
    if (!digest.empty()) {
        s.digest = digest;
    }
    return join(s);
}

std::uint8_t console_class_of(IrResourceKind k) {
    switch (k) {
        case IrResourceKind::ConstantBuffer: return 2;
        case IrResourceKind::Sampler: return 1;
        case IrResourceKind::RWTexture2D:
        case IrResourceKind::RWStructuredBuffer:
        case IrResourceKind::RWByteAddressBuffer: return 3;
        default: return 0;
    }
}

#endif  // PZ_HAS_ZLIB

struct SigningUnavailableScope {
    SigningUnavailableScope() { set_dxil_signing_unavailable_for_testing(true); }
    ~SigningUnavailableScope() { set_dxil_signing_unavailable_for_testing(false); }
};

bool digest_is_zero(const Bytes& c) {
    return std::all_of(c.begin() + 4, c.begin() + 20, [](std::byte b) { return b == std::byte{0}; });
}

}  // namespace

TEST(ConsoleShaderTest, ReaderDescribesLayoutAndAdditions) {
    const Bytes orig = load_original();
    ASSERT_FALSE(orig.empty()) << "m9_external_bindless_sm66_ps.dxil not built (needs the dxc fixture target)";
    const auto plain = read_console_shader(orig);
    ASSERT_TRUE(plain.has_value());
    EXPECT_FALSE(plain->console_layout);
    EXPECT_TRUE(plain->additions.empty());
    EXPECT_EQ(plain->program_kind, 0u);  // pixel

    const auto cb = make_console(orig);
    const auto d = read_console_shader(cb.container);
    ASSERT_TRUE(d.has_value());
    EXPECT_TRUE(d->console_layout);
    EXPECT_TRUE(d->has_xdat_index);
    EXPECT_TRUE(d->has_compiler_options);
    EXPECT_TRUE(d->has_precompiled_programs);
    EXPECT_EQ(d->bitcode_size, cb.bitcode.size());
    EXPECT_EQ(d->shader_model_major, plain->shader_model_major);
    EXPECT_EQ(d->shader_model_minor, plain->shader_model_minor);
    EXPECT_EQ(d->dxil_version, plain->dxil_version);
    ASSERT_EQ(d->additions.size(), 4u);
    EXPECT_EQ(d->additions[0].kind, ConsoleAdditionKind::CompilerOptions);
    EXPECT_EQ(d->additions[0].size, cb.xbop.size());
    EXPECT_EQ(d->additions[1].kind, ConsoleAdditionKind::PrecompiledRaw);
    EXPECT_EQ(d->additions[2].kind, ConsoleAdditionKind::PrecompiledPacked);
    EXPECT_EQ(d->additions[3].kind, ConsoleAdditionKind::ShaderHash);
}

TEST(ConsoleShaderTest, RebuildKeepsBitcodeAndIngestorAcceptsIt) {
    const Bytes orig = load_original();
    ASSERT_FALSE(orig.empty());
    // The console container keeps the original digest: the digest is carried over, not recomputed.
    const auto cb = make_console(orig);
    const auto rebuilt = rebuild_standard_container(cb.container);
    ASSERT_TRUE(rebuilt.has_value());
    const Bytes rebuilt_bitcode = original_bitcode(*rebuilt);
    EXPECT_EQ(rebuilt_bitcode, cb.bitcode);
    EXPECT_EQ(*rebuilt, orig);  // the inverse of the wrapping: the standard container, byte for byte
    const auto rd = read_console_shader(*rebuilt);
    ASSERT_TRUE(rd.has_value());
    EXPECT_FALSE(rd->console_layout);

    auto ing = ExternalDxilIngestor::create(nullptr);
    ASSERT_TRUE(ing.has_value());
    const auto a = (*ing)->ingest_dxil_bytes(orig, "orig");
    ASSERT_TRUE(a.has_value()) << a.error().message;
    const auto b = (*ing)->ingest_dxil_bytes(*rebuilt, "rebuilt");
    ASSERT_TRUE(b.has_value()) << b.error().message;
    EXPECT_EQ(a->metadata.stage, b->metadata.stage);
    EXPECT_EQ(a->metadata.shader_model_minor, b->metadata.shader_model_minor);
    EXPECT_EQ(a->metadata.dxil_hash_lo, b->metadata.dxil_hash_lo);
    EXPECT_EQ(a->metadata.dxil_hash_hi, b->metadata.dxil_hash_hi);
    EXPECT_EQ(a->metadata.bound_resources.size(), b->metadata.bound_resources.size());
    EXPECT_EQ(a->metadata.input_signature.size(), b->metadata.input_signature.size());
    EXPECT_EQ(a->metadata.output_signature.size(), b->metadata.output_signature.size());
    EXPECT_EQ(a->metadata.uses_resource_descriptor_heap, b->metadata.uses_resource_descriptor_heap);
}

TEST(ConsoleShaderTest, StandardContainerPassesThroughUnchanged) {
    const Bytes orig = load_original();
    ASSERT_FALSE(orig.empty());
    const auto r = rebuild_standard_container(orig);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(*r, orig);
}

TEST(ConsoleShaderTest, MalformedContainersAreRefused) {
    const Bytes orig = load_original();
    ASSERT_FALSE(orig.empty());
    // (1) bitcode offset beyond the program.
    {
        auto cb = make_console(orig);
        auto s = split(cb.container);
        for (auto& p : s.parts) {
            if (p.first == kDxil) {
                set32(p.second, 16, 0x00FF0000u);
            }
        }
        const Bytes bad = join(s);
        EXPECT_FALSE(read_console_shader(bad).has_value());
        EXPECT_FALSE(rebuild_standard_container(bad).has_value());
    }
    // (2) index entry past the end of the program.
    {
        auto cb = make_console(orig);
        auto s = split(cb.container);
        for (auto& p : s.parts) {
            if (p.first == kDxil) {
                set32(p.second, 0x24 + 8, 0x10000000u);  // size of the first entry
            }
        }
        const Bytes bad = join(s);
        EXPECT_FALSE(read_console_shader(bad).has_value());
        EXPECT_FALSE(rebuild_standard_container(bad).has_value());
    }
    // (3) truncated container never reads out of bounds.
    for (std::size_t cut : {std::size_t{3}, std::size_t{40}, orig.size() / 2}) {
        const Bytes t(orig.begin(), orig.begin() + static_cast<std::ptrdiff_t>(cut));
        EXPECT_FALSE(read_console_shader(t).has_value());
    }
}

TEST(ConsoleShaderTest, BackendSurfacesAdditionsAndComparesTables) {
    const Bytes orig = load_original();
    ASSERT_FALSE(orig.empty());
    auto backend = BitcodePassthroughBackend::create(nullptr);
    ASSERT_TRUE(backend.has_value()) << backend.error().message;
    const auto cb = make_console(orig);
    const auto r = (*backend)->translate(cb.container);
    ASSERT_TRUE(r.has_value()) << r.error().message;
    EXPECT_EQ(r->backend_id, "bitcode-passthrough");
    EXPECT_EQ(r->backend_version, (*backend)->version());
    EXPECT_EQ(r->binding_source, ConsoleBindingSource::BitcodeMetadata);
    EXPECT_EQ(r->description.additions.size(), 4u);
    EXPECT_EQ(r->compiler_options, cb.xbop);
    EXPECT_TRUE(r->precompiled_tables_decoded);
    ASSERT_EQ(r->precompiled.programs.size(), 1u);
    EXPECT_EQ(r->precompiled.programs[0].hw_stage, "PS");
    EXPECT_EQ(r->precompiled.programs[0].used_resources.size(), 2u);
    EXPECT_EQ(r->precompiled.packed_blobs_left_undecoded, 1u);
    // The CBV at register 77 is not bound by the bitcode: a reported difference, not resolved.
    const bool cbv77 = std::any_of(r->binding_differences.begin(), r->binding_differences.end(),
        [](const std::string& s) { return s.find("CBV register 77") != std::string::npos; });
    EXPECT_TRUE(cbv77);
    EXPECT_FALSE(r->notes.empty());
    EXPECT_FALSE(r->host_dxil.empty());
}

TEST(ConsoleShaderTest, BitcodeThatDoesNotValidateIsNotEligible) {
    const Bytes orig = load_original();
    ASSERT_FALSE(orig.empty());
    auto backend = BitcodePassthroughBackend::create(nullptr);
    ASSERT_TRUE(backend.has_value());
    auto cb = make_console(orig);
    // Corrupt a bitcode byte (keeping the magic): the existing validation must refuse, nothing is patched.
    auto s = split(cb.container);
    for (auto& p : s.parts) {
        if (p.first == kDxil) {
            for (std::size_t i = 0; i < 16; ++i) {
                p.second[0x54 + 64 + i] ^= std::byte{0xFF};
            }
        }
    }
    const Bytes bad = join(s);
    const auto r = (*backend)->translate(bad);
    ASSERT_FALSE(r.has_value());
    EXPECT_NE(std::string(r.error().message).find("not eligible for the bitcode path"), std::string::npos);
    EXPECT_FALSE((*backend)->last_refusal().empty());
}

TEST(ConsoleShaderTest, CacheKeyChangesWithBackendVersionIdAndContainer) {
    const Bytes orig = load_original();
    ASSERT_FALSE(orig.empty());
    const auto cb = make_console(orig);
    const auto k1 = console_shader_cache_key(cb.container, "bitcode-passthrough", 1);
    const auto k2 = console_shader_cache_key(cb.container, "bitcode-passthrough", 2);
    const auto k3 = console_shader_cache_key(cb.container, "other-backend", 1);
    Bytes changed = cb.container;
    changed.back() ^= std::byte{1};
    const auto k4 = console_shader_cache_key(changed, "bitcode-passthrough", 1);
    EXPECT_TRUE(k1.is_valid());
    EXPECT_EQ(k1, console_shader_cache_key(cb.container, "bitcode-passthrough", 1));
    EXPECT_NE(k1, k2);
    EXPECT_NE(k1, k3);
    EXPECT_NE(k1, k4);
}

// Digest handling: rebuild_standard_container carries the digest over and never recomputes it. A
// rebuilt container handed to the host is signed by the real validator (validate_and_sign_dxil_
// container), so whatever digest the console container carried (stale, zero) no longer matters;
// an untouched standard container passes through bit for bit and a zero digest there is still
// refused by the ingestor as "unsigned" (we never sign what we did not rebuild).
TEST(ConsoleShaderTest, DigestIsCarriedOverAndUnsignedIsRefusedWithReason) {
    const Bytes orig = load_original();
    ASSERT_FALSE(orig.empty());
    auto backend = BitcodePassthroughBackend::create(nullptr);
    ASSERT_TRUE(backend.has_value());
    const auto stale = make_console(orig, false, Bytes(16, std::byte{0x11}));
    EXPECT_TRUE((*backend)->translate(stale.container).has_value());
    // Changed by this increment: a rebuilt container with a zero digest used to be refused as
    // "unsigned"; it is now signed by the validator and accepted.
    const auto zero_digest = make_console(orig, false, Bytes(16, std::byte{0}));
    const auto signed_r = (*backend)->translate(zero_digest.container);
    ASSERT_TRUE(signed_r.has_value()) << signed_r.error().message;
    // The untouched (non-console) container is not ours to sign: still refused as unsigned.
    auto plain_unsigned = split(orig);
    plain_unsigned.digest.assign(16, std::byte{0});
    const auto r = (*backend)->translate(join(plain_unsigned));
    ASSERT_FALSE(r.has_value());
    EXPECT_NE((*backend)->last_refusal().find("unsigned"), std::string::npos);
}

// ---- Pinned cache key (the shared DualHash128 must not change any key) ------------------------
TEST(ConsoleShaderTest, CacheKeyIsPinnedAcrossTheHashDeduplication) {
    Bytes c(16);
    for (std::size_t i = 0; i < c.size(); ++i) {
        c[i] = static_cast<std::byte>(i);
    }
    // Value computed independently (a script mirroring the hash) before DualHash128 moved to
    // pipeline_cache.hpp; the move must not change it.
    const auto k = console_shader_cache_key(c, "bitcode-passthrough", 1);
    EXPECT_EQ(k.lo, 0xb47e37bc554d4f5aULL);
    EXPECT_EQ(k.hi, 0xeba72231794fd68fULL);
    DualHash128 h;
    h.feed_pod(static_cast<std::uint64_t>(c.size()));
    h.feed_bytes(c.data(), c.size());
    h.feed_string("bitcode-passthrough");
    h.feed_pod(std::uint32_t{1});
    EXPECT_EQ(h.finalize(), k);
}

// ---- Signing ------------------------------------------------------------------------------------
TEST(ConsoleShaderTest, RebuiltContainerIsSignedByTheValidatorAndThenAccepted) {
    const Bytes orig = load_original();
    ASSERT_FALSE(orig.empty());
    const auto cb = make_console(orig, false, Bytes(16, std::byte{0}));
    const auto rebuilt = rebuild_standard_container(cb.container);
    ASSERT_TRUE(rebuilt.has_value());
    EXPECT_TRUE(digest_is_zero(*rebuilt));  // rebuilding alone never signs

    auto ing = ExternalDxilIngestor::create(nullptr);
    ASSERT_TRUE(ing.has_value());
    EXPECT_FALSE((*ing)->ingest_dxil_bytes(*rebuilt, "unsigned").has_value());

    std::string text;
    const auto signed_c = validate_and_sign_dxil_container(*rebuilt, &text);
    ASSERT_TRUE(signed_c.has_value()) << text;
    EXPECT_EQ(signed_c->size(), rebuilt->size());
    EXPECT_FALSE(digest_is_zero(*signed_c));
    // Only the digest field differs from the rebuilt container.
    EXPECT_TRUE(std::equal(signed_c->begin() + 20, signed_c->end(), rebuilt->begin() + 20));
    const auto accepted = (*ing)->ingest_dxil_bytes(*signed_c, "signed");
    ASSERT_TRUE(accepted.has_value()) << accepted.error().message;
    EXPECT_TRUE(accepted->validator_passed);
    // The validator's digest of the original bitcode container is the original's own digest.
    EXPECT_EQ(*signed_c, orig);
}

TEST(ConsoleShaderTest, BackendHandsTheHostASignedContainerForRebuiltShadersOnly) {
    const Bytes orig = load_original();
    ASSERT_FALSE(orig.empty());
    auto backend = BitcodePassthroughBackend::create(nullptr);
    ASSERT_TRUE(backend.has_value());
    const auto cb = make_console(orig, true, Bytes(16, std::byte{0}));
    const auto r = (*backend)->translate(cb.container);
    ASSERT_TRUE(r.has_value()) << r.error().message;
    EXPECT_FALSE(digest_is_zero(r->host_dxil));
    const bool noted = std::any_of(r->notes.begin(), r->notes.end(),
        [](const std::string& n) { return n.find("signed in place by the DXIL validator") != std::string::npos; });
    EXPECT_TRUE(noted);
    // An untouched container passes through bit for bit, with no signing note.
    const auto p = (*backend)->translate(orig);
    ASSERT_TRUE(p.has_value()) << p.error().message;
    EXPECT_EQ(p->host_dxil, orig);
    const bool noted_plain = std::any_of(p->notes.begin(), p->notes.end(),
        [](const std::string& n) { return n.find("signed in place") != std::string::npos; });
    EXPECT_FALSE(noted_plain);
}

TEST(ConsoleShaderTest, SigningRefusesWhatTheValidatorRefusesWithItsOwnText) {
    const Bytes orig = load_original();
    ASSERT_FALSE(orig.empty());
    auto s = split(orig);
    for (auto& p : s.parts) {
        if (p.first == kDxil) {
            for (std::size_t i = 0; i < 16; ++i) {
                p.second[0x54 + 64 + i] ^= std::byte{0xFF};
            }
        }
    }
    std::string text;
    const auto r = validate_and_sign_dxil_container(join(s), &text);
    ASSERT_FALSE(r.has_value());
    EXPECT_NE(text.find("IDxcValidator refused"), std::string::npos) << text;
    EXPECT_GT(text.size(), std::string("IDxcValidator refused the container (validation failed)").size());
    EXPECT_FALSE(validate_and_sign_dxil_container(Bytes(8)).has_value());
}

TEST(ConsoleShaderTest, RebuiltContainerIsRefusedWithTheReasonWhenSigningIsUnavailable) {
    const Bytes orig = load_original();
    ASSERT_FALSE(orig.empty());
    auto backend = BitcodePassthroughBackend::create(nullptr);
    ASSERT_TRUE(backend.has_value());
    const auto cb = make_console(orig);
    {
        // Simulated through the test seam (dxil.dll itself is not touched).
        SigningUnavailableScope unavailable;
        std::string text;
        EXPECT_FALSE(validate_and_sign_dxil_container(orig, &text).has_value());
        EXPECT_NE(text.find("unavailable"), std::string::npos);
        const auto r = (*backend)->translate(cb.container);
        ASSERT_FALSE(r.has_value());
        EXPECT_NE(std::string(r.error().message).find("could not be validated and signed"), std::string::npos);
        const std::string why = (*backend)->last_refusal();
        EXPECT_NE(why.find("could not be signed"), std::string::npos) << why;
        EXPECT_NE(why.find("unavailable"), std::string::npos) << why;
        // No fallback digest: an untouched container needs no signing and still passes.
        EXPECT_TRUE((*backend)->translate(orig).has_value());
    }
    EXPECT_TRUE((*backend)->translate(cb.container).has_value());
}

// ---- Packed (XBCH) precompiled tables ----------------------------------------------------------
TEST(ConsoleShaderTest, InflateAvailabilityMatchesTheBuild) {
#ifdef PZ_HAS_ZLIB
    EXPECT_TRUE(console_shader_has_inflate());
#else
    EXPECT_FALSE(console_shader_has_inflate());
    const auto r = unpack_xbch_blob(Bytes(32));
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().category, core::ErrorCategory::UnsupportedFeature);
#endif
}

#ifdef PZ_HAS_ZLIB
TEST(ConsoleShaderTest, PackedTablesThatMatchTheBitcodeBindingsAreDecodedAndCompared) {
    const Bytes orig = load_original();
    ASSERT_FALSE(orig.empty());
    auto ing = ExternalDxilIngestor::create(nullptr);
    ASSERT_TRUE(ing.has_value());
    const auto meta = (*ing)->ingest_dxil_bytes(orig, "orig");
    ASSERT_TRUE(meta.has_value());
    UsedList used;
    for (const auto& b : meta->metadata.bound_resources) {
        used.emplace_back(console_class_of(b.kind), b.shader_register);
    }
    RecordProperty("bitcode_bound_resources", static_cast<int>(used.size()));
    const Bytes container = make_console_blobs(orig, {{0x0D, make_xbch(make_fssm_with(used))}});

    const auto d = read_console_shader(container);
    ASSERT_TRUE(d.has_value());
    const auto tables = decode_precompiled_tables(container, *d);
    ASSERT_TRUE(tables.has_value()) << tables.error().message;
    EXPECT_EQ(tables->packed_blobs_decoded, 1u);
    EXPECT_EQ(tables->packed_blobs_left_undecoded, 0u);
    EXPECT_TRUE(tables->packed_blob_failures.empty());
    ASSERT_EQ(tables->programs.size(), 1u);
    EXPECT_EQ(tables->programs[0].hw_stage, "PS");
    EXPECT_EQ(tables->programs[0].used_resources.size(), used.size());
    EXPECT_TRUE(compare_tables_with_bindings(*tables, meta->metadata).empty());

    auto backend = BitcodePassthroughBackend::create(nullptr);
    ASSERT_TRUE(backend.has_value());
    const auto r = (*backend)->translate(container);
    ASSERT_TRUE(r.has_value()) << r.error().message;
    EXPECT_TRUE(r->precompiled_tables_decoded);
    EXPECT_EQ(r->precompiled.packed_blobs_decoded, 1u);
    EXPECT_EQ(r->precompiled.packed_blobs_left_undecoded, 0u);
    EXPECT_TRUE(r->binding_differences.empty());
}

TEST(ConsoleShaderTest, PackedTablesThatDifferFromTheBitcodeAreReported) {
    const Bytes orig = load_original();
    ASSERT_FALSE(orig.empty());
    const Bytes container = make_console_blobs(orig, {{0x0D, make_xbch(make_fssm())}});
    auto backend = BitcodePassthroughBackend::create(nullptr);
    ASSERT_TRUE(backend.has_value());
    const auto r = (*backend)->translate(container);
    ASSERT_TRUE(r.has_value()) << r.error().message;
    EXPECT_EQ(r->precompiled.packed_blobs_decoded, 1u);
    EXPECT_EQ(r->precompiled.packed_blobs_left_undecoded, 0u);
    ASSERT_EQ(r->precompiled.programs.size(), 1u);
    EXPECT_EQ(r->precompiled.programs[0].used_resources.size(), 2u);
    const bool cbv77 = std::any_of(r->binding_differences.begin(), r->binding_differences.end(),
        [](const std::string& s) { return s.find("CBV register 77") != std::string::npos; });
    EXPECT_TRUE(cbv77);
}

TEST(ConsoleShaderTest, PackedAndUnpackedBlobsAreBothDecoded) {
    const Bytes orig = load_original();
    ASSERT_FALSE(orig.empty());
    const Bytes container = make_console_blobs(orig,
        {{0x0C, make_fssm_with({{2, 5}})}, {0x0D, make_xbch(make_fssm_with({{0, 3}, {1, 4}}))}});
    const auto d = read_console_shader(container);
    ASSERT_TRUE(d.has_value());
    const auto t = decode_precompiled_tables(container, *d);
    ASSERT_TRUE(t.has_value());
    ASSERT_EQ(t->programs.size(), 2u);
    EXPECT_EQ(t->programs[0].used_resources.size(), 1u);  // index order: the raw blob first
    EXPECT_EQ(t->programs[1].used_resources.size(), 2u);
    EXPECT_EQ(t->packed_blobs_decoded, 1u);
}

TEST(ConsoleShaderTest, UndecodablePackedBlobIsReportedNotTreatedAsAbsent) {
    const Bytes orig = load_original();
    ASSERT_FALSE(orig.empty());
    Bytes good = make_xbch(make_fssm());
    Bytes bad = good;
    bad.resize(bad.size() - 3);  // truncated stream, packed size still claims the full length
    const Bytes container = make_console_blobs(orig, {{0x0D, bad}});
    auto backend = BitcodePassthroughBackend::create(nullptr);
    ASSERT_TRUE(backend.has_value());
    const auto r = (*backend)->translate(container);
    ASSERT_TRUE(r.has_value()) << r.error().message;
    EXPECT_EQ(r->precompiled.packed_blobs_left_undecoded, 1u);
    EXPECT_EQ(r->precompiled.packed_blobs_decoded, 0u);
    ASSERT_EQ(r->precompiled.packed_blob_failures.size(), 1u);
    EXPECT_FALSE(r->precompiled.packed_blob_failures[0].reason.empty());
    EXPECT_FALSE(r->precompiled_tables_decoded);
    const bool noted = std::any_of(r->notes.begin(), r->notes.end(),
        [](const std::string& n) { return n.find("could not be decoded") != std::string::npos; });
    EXPECT_TRUE(noted);
    // A well-formed XBCH that wraps something that is not an FSSM blob fails at the FSSM decoder.
    const Bytes not_fssm = make_xbch(Bytes(64, std::byte{7}));
    const Bytes c2 = make_console_blobs(orig, {{0x0D, not_fssm}});
    const auto d2 = read_console_shader(c2);
    ASSERT_TRUE(d2.has_value());
    const auto t2 = decode_precompiled_tables(c2, *d2);
    ASSERT_TRUE(t2.has_value());
    EXPECT_EQ(t2->packed_blobs_left_undecoded, 1u);
    ASSERT_EQ(t2->packed_blob_failures.size(), 1u);
    EXPECT_NE(t2->packed_blob_failures[0].reason.find("FSSM"), std::string::npos);
}

TEST(ConsoleShaderTest, XbchStreamsAreUnpackedStrictlyEachFailureWithItsOwnReason) {
    const Bytes plain = make_fssm();
    const Bytes stream = zlib_stream(plain);
    const Bytes good = xbch_wrap(stream, stream.size(), plain.size());
    const auto ok = unpack_xbch_blob(good);
    ASSERT_TRUE(ok.has_value()) << ok.error().message;
    EXPECT_EQ(*ok, plain);

    std::set<std::string> reasons;
    auto expect_refused = [&](const char* what, const Bytes& blob, const char* needle) {
        const auto r = unpack_xbch_blob(blob);
        ASSERT_FALSE(r.has_value()) << what;
        const std::string msg(r.error().message);
        EXPECT_NE(msg.find(needle), std::string::npos) << what << ": " << msg;
        reasons.insert(msg);
    };
    expect_refused("short header", Bytes(good.begin(), good.begin() + 10), "shorter than its 24-byte header");
    {
        Bytes b = good;
        b[0] = std::byte{'Y'};
        expect_refused("magic", b, "lacks XBCH magic");
    }
    expect_refused("version", xbch_wrap(stream, stream.size(), plain.size(), 9), "unknown XBCH version");
    expect_refused("declared size above the limit",
                   xbch_wrap(stream, stream.size(), kConsoleMaxUnpackedBlobSize + 1), "above the 16 MiB limit");
    expect_refused("packed size beyond the blob", xbch_wrap(stream, stream.size() + 1, plain.size()),
                   "runs past the end of the blob");
    {
        Bytes cut(stream.begin(), stream.end() - 4);
        expect_refused("truncated stream", xbch_wrap(cut, cut.size(), plain.size()), "truncated");
    }
    {
        Bytes bad = stream;
        bad[bad.size() / 2] ^= std::byte{0x5A};
        bad[bad.size() - 1] ^= std::byte{0xFF};  // also breaks the adler32 trailer
        expect_refused("corrupt stream", xbch_wrap(bad, bad.size(), plain.size()), "corrupt");
    }
    expect_refused("stated size smaller than the output", xbch_wrap(stream, stream.size(), plain.size() - 1),
                   "more than its stated unpacked size");
    expect_refused("stated size larger than the output", xbch_wrap(stream, stream.size(), plain.size() + 1),
                   "less than its stated unpacked size");
    {
        Bytes b = good;
        b.push_back(std::byte{0x41});
        expect_refused("trailing garbage after the blob", b, "non-zero trailing bytes");
    }
    {
        Bytes padded = stream;
        padded.insert(padded.end(), 3, std::byte{0x41});
        expect_refused("data after the end of the zlib stream, inside the packed region",
                       xbch_wrap(padded, padded.size(), plain.size()), "after the end of the zlib stream");
    }
    {
        // Zero padding after the declared region is tolerated (index entries may be padded).
        Bytes b = good;
        b.insert(b.end(), 3, std::byte{0});
        const auto padded_ok = unpack_xbch_blob(b);
        EXPECT_TRUE(padded_ok.has_value());
    }
    {
        // A decompression bomb (16 MiB of zeros in a few KiB) with a small stated size is refused
        // without producing more than the stated size plus one byte.
        const Bytes zeros(16u << 20, std::byte{0});
        const Bytes bomb = zlib_stream(zeros);
        EXPECT_LT(bomb.size(), 64u * 1024u);
        expect_refused("bomb vs small stated size", xbch_wrap(bomb, bomb.size(), 16), "more than its stated unpacked size");
        // ... and one that really is at the limit is accepted.
        const auto at_limit = unpack_xbch_blob(xbch_wrap(bomb, bomb.size(), zeros.size()));
        ASSERT_TRUE(at_limit.has_value()) << at_limit.error().message;
        EXPECT_EQ(at_limit->size(), zeros.size());
    }
    // Every refusal above carries a distinct text (the bomb and "smaller" cases share one on purpose).
    EXPECT_GE(reasons.size(), 11u);
}
#endif

}  // namespace pz::graphics::tests
