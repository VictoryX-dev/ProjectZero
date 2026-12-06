// SPDX-License-Identifier: GPL-3.0-or-later
// M11-A WP-T: ADR-060 static TLS templates inside merged sections.
//
// 1. Acceptance (item 1): a template lying wholly inside one non-executable section, at any offset
//    and under any section name, is well formed and loads.
// 2. Rejection (item 3): one test per retained condition, each built by patching bytes of a valid
//    in-memory image (every patch is documented at its call site). Each patched image is rejected by
//    PeParser with the condition-specific reason and by ModuleLoader with UnsupportedFeature, and
//    leaves no module loaded and no donor slot leased.
// 3. Donor-slot zeroing (item 2, Milestone 4 payload): payload_tls_static_rejected.dll now loads;
//    its code addresses an offset outside its 24-byte block (0x100 in a release build), and that
//    out-of-block access reads zeros
//    on first use of a thread and when the slot is reused after another module wrote non-zero data.

#include <gtest/gtest.h>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/exec/execution_engine.hpp"
#include "pz/exec/host_imports.hpp"
#include "pz/exec/module_loader.hpp"
#include "pz/exec/pe_parser.hpp"
#include "pz/exec/static_tls.hpp"
#include "pz/exec/unwind_registry.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/memory_units.hpp"
#include "pz/memory/physical_memory.hpp"

namespace pz::m11::tls_tests {
namespace {

using core::ErrorCategory;
using exec::ModuleHandle;
using exec::StaticTlsSlotBank;

constexpr const char* kPolluterDll = "payload_m11_tls_slot_polluter.dll";
constexpr const char* kM7TlsDll = "payload_m7_static_tls.dll";
constexpr const char* kM4TlsDll = "payload_tls_static_rejected.dll";

[[nodiscard]] std::vector<std::byte> read_binary_file(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        return {};
    }
    const auto sz = static_cast<std::size_t>(ifs.tellg());
    std::vector<std::byte> out(sz);
    ifs.seekg(0, std::ios::beg);
    ifs.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(sz));
    return out;
}

[[nodiscard]] std::vector<std::byte> read_payload(const char* name) {
    return read_binary_file(std::filesystem::path(PZ_PAYLOAD_DIR) / name);
}

// Minimal PE32+ view over an in-memory image for byte-level patching in tests.
class PeImageBytes {
public:
    explicit PeImageBytes(std::vector<std::byte> bytes) : bytes_(std::move(bytes)) {
        IMAGE_DOS_HEADER dos{};
        if (bytes_.size() < sizeof(dos)) {
            return;
        }
        std::memcpy(&dos, bytes_.data(), sizeof(dos));
        if (dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0) {
            return;
        }
        nt_off_ = static_cast<std::size_t>(dos.e_lfanew);
        if (nt_off_ + sizeof(IMAGE_NT_HEADERS64) > bytes_.size()) {
            return;
        }
        std::memcpy(&nt_, bytes_.data() + nt_off_, sizeof(nt_));
        if (nt_.Signature != IMAGE_NT_SIGNATURE || nt_.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
            return;
        }
        sec_off_ = nt_off_ + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) + nt_.FileHeader.SizeOfOptionalHeader;
        for (std::size_t i = 0; i < nt_.FileHeader.NumberOfSections; ++i) {
            IMAGE_SECTION_HEADER s{};
            std::memcpy(&s, bytes_.data() + sec_off_ + i * sizeof(s), sizeof(s));
            sections_.push_back(s);
        }
        const auto& dir = nt_.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
        if (dir.VirtualAddress == 0u) {
            return;
        }
        const auto off = file_offset_of(dir.VirtualAddress);
        if (!off.has_value()) {
            return;
        }
        tls_off_ = *off;
        valid_ = true;
    }

    [[nodiscard]] bool valid() const noexcept { return valid_; }
    [[nodiscard]] const std::vector<std::byte>& bytes() const noexcept { return bytes_; }
    [[nodiscard]] std::uint64_t image_base() const noexcept { return nt_.OptionalHeader.ImageBase; }
    [[nodiscard]] std::uint32_t size_of_image() const noexcept { return nt_.OptionalHeader.SizeOfImage; }

    [[nodiscard]] IMAGE_TLS_DIRECTORY64 tls() const {
        IMAGE_TLS_DIRECTORY64 t{};
        std::memcpy(&t, bytes_.data() + tls_off_, sizeof(t));
        return t;
    }
    void set_tls(const IMAGE_TLS_DIRECTORY64& t) { std::memcpy(bytes_.data() + tls_off_, &t, sizeof(t)); }

    [[nodiscard]] static std::string name_of(const IMAGE_SECTION_HEADER& s) {
        char n[9]{};
        std::memcpy(n, s.Name, 8);
        return std::string{n};
    }
    [[nodiscard]] static std::uint32_t extent_of(const IMAGE_SECTION_HEADER& s) {
        return std::max<std::uint32_t>(s.Misc.VirtualSize, s.SizeOfRawData);
    }
    [[nodiscard]] std::optional<IMAGE_SECTION_HEADER> section(std::string_view name) const {
        for (const auto& s : sections_) {
            if (name_of(s) == name) {
                return s;
            }
        }
        return std::nullopt;
    }
    [[nodiscard]] std::optional<IMAGE_SECTION_HEADER> section_containing(std::uint64_t rva) const {
        for (const auto& s : sections_) {
            if (rva >= s.VirtualAddress && rva < static_cast<std::uint64_t>(s.VirtualAddress) + extent_of(s)) {
                return s;
            }
        }
        return std::nullopt;
    }
    // The section that follows `s` in RVA order.
    [[nodiscard]] std::optional<IMAGE_SECTION_HEADER> next_section(const IMAGE_SECTION_HEADER& s) const {
        std::optional<IMAGE_SECTION_HEADER> best{};
        for (const auto& c : sections_) {
            if (c.VirtualAddress > s.VirtualAddress && (!best || c.VirtualAddress < best->VirtualAddress)) {
                best = c;
            }
        }
        return best;
    }
    [[nodiscard]] std::optional<std::size_t> file_offset_of(std::uint64_t rva) const {
        for (const auto& s : sections_) {
            if (rva >= s.VirtualAddress && rva < static_cast<std::uint64_t>(s.VirtualAddress) + s.SizeOfRawData) {
                return static_cast<std::size_t>(s.PointerToRawData + (rva - s.VirtualAddress));
            }
        }
        return std::nullopt;
    }
    void write_u64_at_rva(std::uint64_t rva, std::uint64_t value) {
        const auto off = file_offset_of(rva);
        ASSERT_TRUE(off.has_value());
        std::memcpy(bytes_.data() + *off, &value, sizeof(value));
    }
    [[nodiscard]] std::uint64_t read_u64_at_rva(std::uint64_t rva) const {
        std::uint64_t v = 0;
        const auto off = file_offset_of(rva);
        if (off.has_value()) {
            std::memcpy(&v, bytes_.data() + *off, sizeof(v));
        }
        return v;
    }
    // Renames a section header in place (8-byte name field, zero padded).
    void rename_section(std::string_view from, std::string_view to) {
        for (std::size_t i = 0; i < sections_.size(); ++i) {
            if (name_of(sections_[i]) == from) {
                std::array<char, 8> n{};
                std::memcpy(n.data(), to.data(), std::min<std::size_t>(to.size(), 8u));
                std::memcpy(sections_[i].Name, n.data(), 8);
                std::memcpy(bytes_.data() + sec_off_ + i * sizeof(IMAGE_SECTION_HEADER), &sections_[i],
                            sizeof(IMAGE_SECTION_HEADER));
                return;
            }
        }
        FAIL() << "no section " << from;
    }

private:
    std::vector<std::byte> bytes_;
    IMAGE_NT_HEADERS64 nt_{};
    std::size_t nt_off_{0};
    std::size_t sec_off_{0};
    std::size_t tls_off_{0};
    std::vector<IMAGE_SECTION_HEADER> sections_{};
    bool valid_{false};
};

// One guest address space + loader + engine per test.
struct LoaderEnv {
    memory::MemoryBudgetTracker budget{memory::MemoryBudgetConfig::series_x_configurable()};
    memory::PhysicalMemoryManager phys{budget};
    std::unique_ptr<memory::GuestVaManager> va{};
    exec::UnwindRegistry unwind{};
    std::unique_ptr<exec::ModuleLoader> loader{};
    std::unique_ptr<exec::ExecutionEngine> engine{};
    exec::HostImportRegistry imports{};

    LoaderEnv() {
        StaticTlsSlotBank::instance().set_donor_search_directory(PZ_TLS_DONOR_DIR);
        memory::GuestVaConfig cfg{};
        cfg.aperture_size = memory::binary_mib(32);
        cfg.mode = memory::AddressingMode::DirectIdentity;
        cfg.partition_count = 4;
        auto va_res = memory::GuestVaManager::create(cfg, budget, phys);
        if (va_res.has_value()) {
            va = std::move(*va_res);
            loader = std::make_unique<exec::ModuleLoader>(*va, phys, unwind);
            engine = std::make_unique<exec::ExecutionEngine>(*loader, *va);
        }
    }
    ~LoaderEnv() {
        engine.reset();
        loader.reset();
    }
    LoaderEnv(const LoaderEnv&) = delete;
    LoaderEnv& operator=(const LoaderEnv&) = delete;
};

[[nodiscard]] std::uint32_t leased_slots() {
    return StaticTlsSlotBank::instance().leased_slot_count();
}

// Asserts the unpatched base image is well formed and loads (and unloads) cleanly, so a rejection
// of a patched copy can only come from the patch.
void expect_base_loads(const std::vector<std::byte>& bytes) {
    const auto parsed = exec::parse_pe_image(bytes);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    ASSERT_TRUE(parsed->tls.present);
    ASSERT_TRUE(parsed->tls.well_formed_for_static_tls) << parsed->tls.tls_rejection_reason;
    ASSERT_TRUE(parsed->features.supported_for_execution) << parsed->features.unsupported_reason;
    LoaderEnv env;
    ASSERT_NE(env.loader, nullptr);
    auto mod = env.loader->load_module(bytes, env.imports);
    ASSERT_TRUE(mod.has_value()) << mod.error().message;
    EXPECT_TRUE(env.loader->unload_module(*mod).has_value());
}

// Asserts a patched image is rejected for the expected reason by PeParser and with
// UnsupportedFeature by ModuleLoader, and that nothing stays loaded or leased.
void expect_rejected(const PeImageBytes& image, std::string_view reason_fragment) {
    const auto parsed = exec::parse_pe_image(image.bytes());
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    EXPECT_TRUE(parsed->features.has_static_tls);
    EXPECT_FALSE(parsed->tls.well_formed_for_static_tls);
    EXPECT_NE(std::string_view{parsed->tls.tls_rejection_reason}.find(reason_fragment), std::string_view::npos)
        << "reason: " << parsed->tls.tls_rejection_reason << " expected fragment: " << reason_fragment;
    EXPECT_FALSE(parsed->features.supported_for_execution);
    EXPECT_FALSE(parsed->features.supported_with_extended_loader);

    LoaderEnv env;
    ASSERT_NE(env.loader, nullptr);
    const std::size_t modules_before = env.loader->loaded_module_count();
    const std::uint32_t slots_before = leased_slots();
    auto mod = env.loader->load_module(image.bytes(), env.imports);
    ASSERT_FALSE(mod.has_value());
    EXPECT_EQ(mod.error().category, ErrorCategory::UnsupportedFeature) << mod.error().message;
    EXPECT_EQ(env.loader->loaded_module_count(), modules_before);
    EXPECT_FALSE(env.loader->has_any_static_tls_modules());
    EXPECT_EQ(leased_slots(), slots_before);

    // Every load option combination that could widen acceptance still rejects.
    exec::ModuleLoadOptions opt{};
    opt.allow_delay_imports = true;
    opt.allow_forwarded_exports = true;
    opt.allow_ordinal_imports = true;
    opt.prefer_preferred_base = false;
    auto mod2 = env.loader->load_module(image.bytes(), env.imports, opt);
    ASSERT_FALSE(mod2.has_value());
    EXPECT_EQ(mod2.error().category, ErrorCategory::UnsupportedFeature) << mod2.error().message;
    EXPECT_EQ(env.loader->loaded_module_count(), modules_before);
    EXPECT_EQ(leased_slots(), slots_before);
}

class M11TlsRules : public ::testing::Test {
protected:
    void SetUp() override {
        polluter_ = read_payload(kPolluterDll);
        m7_ = read_payload(kM7TlsDll);
        ASSERT_FALSE(polluter_.empty());
        ASSERT_FALSE(m7_.empty());
        PeImageBytes p{polluter_};
        ASSERT_TRUE(p.valid());
        const auto t = p.tls();
        tls_ = t;
        base_ = p.image_base();
        const auto rdata = p.section(".rdata");
        ASSERT_TRUE(rdata.has_value());
        // The freestanding payload is linked by the reference linker too: its template is merged
        // into .rdata at a non-zero offset (the input class ADR-060 accepts).
        const auto start_rva = t.StartAddressOfRawData - base_;
        ASSERT_GT(start_rva, rdata->VirtualAddress);
        ASSERT_LE(t.EndAddressOfRawData - base_,
                  static_cast<std::uint64_t>(rdata->VirtualAddress) + PeImageBytes::extent_of(*rdata));
        ASSERT_FALSE(p.section(".tls").has_value());
    }

    std::vector<std::byte> polluter_{};
    std::vector<std::byte> m7_{};
    IMAGE_TLS_DIRECTORY64 tls_{};
    std::uint64_t base_{0};
};

// ---- Item 1: acceptance ---------------------------------------------------------------------------

TEST_F(M11TlsRules, MergedTemplateInsideRdataIsWellFormedAndLoads) {
    expect_base_loads(polluter_);
    // The dedicated-section layout accepted since Milestone 7 stays accepted.
    expect_base_loads(m7_);
}

TEST_F(M11TlsRules, SectionNameCarriesNoMeaning) {
    // Patch: rename the section holding the template from ".rdata" to ".zzdata" (8-byte name field
    // of its IMAGE_SECTION_HEADER). The range check alone decides; the image stays well formed.
    PeImageBytes p{polluter_};
    p.rename_section(".rdata", ".zzdata");
    expect_base_loads(p.bytes());
}

TEST_F(M11TlsRules, EmptyTemplateWithZeroFillInsideOneSectionIsWellFormed) {
    // Patch: EndAddressOfRawData = StartAddressOfRawData (empty template) and SizeOfZeroFill = 0x40.
    // [Start, Start) lies inside .rdata; End >= Start holds.
    PeImageBytes p{polluter_};
    auto t = p.tls();
    t.EndAddressOfRawData = t.StartAddressOfRawData;
    t.SizeOfZeroFill = 0x40u;
    p.set_tls(t);
    expect_base_loads(p.bytes());
}

TEST_F(M11TlsRules, TemplateAtAnyOffsetOfAWritableDataSectionIsWellFormed) {
    // Patch: move [Start, End) to the 4 bytes at offset 0 of .data (writable, not executable; a
    // different section with a different name from the original .rdata).
    PeImageBytes p{polluter_};
    const auto data = p.section(".data");
    ASSERT_TRUE(data.has_value());
    auto t = p.tls();
    t.StartAddressOfRawData = base_ + data->VirtualAddress;
    t.EndAddressOfRawData = t.StartAddressOfRawData + 4u;
    p.set_tls(t);
    expect_base_loads(p.bytes());
}

// ---- Item 3: one negative test per condition ------------------------------------------------------

TEST_F(M11TlsRules, TemplateSpanningTwoSectionsIsRejected) {
    // Patch: keep StartAddressOfRawData inside .rdata; set EndAddressOfRawData to 8 bytes into the
    // next section, so [Start, End) crosses the end of .rdata. Total stays below 64 KiB.
    PeImageBytes p{polluter_};
    const auto rdata = p.section(".rdata");
    ASSERT_TRUE(rdata.has_value());
    const auto next = p.next_section(*rdata);
    ASSERT_TRUE(next.has_value());
    ASSERT_EQ(next->Characteristics & IMAGE_SCN_MEM_EXECUTE, 0u);
    auto t = p.tls();
    t.EndAddressOfRawData = base_ + next->VirtualAddress + 8u;
    ASSERT_LT(t.EndAddressOfRawData - t.StartAddressOfRawData, 0x10000u);
    p.set_tls(t);
    expect_rejected(p, "spans more than one section");
}

TEST_F(M11TlsRules, TemplateInExecutableSectionIsRejected) {
    // Patch: [Start, End) = 0x40 bytes at offset 0x10 of .text (IMAGE_SCN_MEM_EXECUTE).
    PeImageBytes p{polluter_};
    const auto text = p.section(".text");
    ASSERT_TRUE(text.has_value());
    ASSERT_NE(text->Characteristics & IMAGE_SCN_MEM_EXECUTE, 0u);
    ASSERT_GE(PeImageBytes::extent_of(*text), 0x50u);
    auto t = p.tls();
    t.StartAddressOfRawData = base_ + text->VirtualAddress + 0x10u;
    t.EndAddressOfRawData = t.StartAddressOfRawData + 0x40u;
    p.set_tls(t);
    expect_rejected(p, "executable section");
}

TEST_F(M11TlsRules, TemplateRangeOutsideTheImageIsRejected) {
    {
        // Patch: [Start, End) = 8 bytes at RVA SizeOfImage + 0x100 (beyond the image).
        PeImageBytes p{polluter_};
        auto t = p.tls();
        t.StartAddressOfRawData = base_ + p.size_of_image() + 0x100u;
        t.EndAddressOfRawData = t.StartAddressOfRawData + 8u;
        p.set_tls(t);
        expect_rejected(p, "outside the image");
    }
    {
        // Patch: StartAddressOfRawData below ImageBase (VA ImageBase - 0x1000).
        PeImageBytes p{polluter_};
        auto t = p.tls();
        t.StartAddressOfRawData = base_ - 0x1000u;
        t.EndAddressOfRawData = t.StartAddressOfRawData + 8u;
        p.set_tls(t);
        expect_rejected(p, "outside the image");
    }
    {
        // Patch: Start inside the last section, End 8 bytes beyond SizeOfImage.
        PeImageBytes p{polluter_};
        const auto reloc = p.section(".reloc");
        ASSERT_TRUE(reloc.has_value());
        auto t = p.tls();
        t.StartAddressOfRawData = base_ + reloc->VirtualAddress;
        t.EndAddressOfRawData = base_ + p.size_of_image() + 8u;
        p.set_tls(t);
        expect_rejected(p, "outside the image");
    }
    {
        // Patch: End wraps the 64-bit address space (End - Start + Start overflows on the RVA add).
        PeImageBytes p{polluter_};
        auto t = p.tls();
        t.StartAddressOfRawData = 0xFFFF'FFFF'FFFF'FFF0ULL;
        t.EndAddressOfRawData = 0xFFFF'FFFF'FFFF'FFFFULL;
        p.set_tls(t);
        expect_rejected(p, "outside the image");
    }
    {
        // Patch: [Start, End) = 8 bytes inside the image but in the gap between the end of .text's
        // extent and the start of the next section (no section contains it).
        PeImageBytes p{polluter_};
        const auto text = p.section(".text");
        ASSERT_TRUE(text.has_value());
        const auto next = p.next_section(*text);
        ASSERT_TRUE(next.has_value());
        const std::uint64_t gap_rva = static_cast<std::uint64_t>(text->VirtualAddress) + PeImageBytes::extent_of(*text);
        ASSERT_LT(gap_rva + 8u, next->VirtualAddress);
        auto t = p.tls();
        t.StartAddressOfRawData = base_ + gap_rva;
        t.EndAddressOfRawData = t.StartAddressOfRawData + 8u;
        p.set_tls(t);
        expect_rejected(p, "does not start inside any section");
    }
}

TEST_F(M11TlsRules, EndBeforeStartIsRejected) {
    // Patch: swap StartAddressOfRawData and EndAddressOfRawData.
    PeImageBytes p{polluter_};
    auto t = p.tls();
    std::swap(t.StartAddressOfRawData, t.EndAddressOfRawData);
    ASSERT_LT(t.EndAddressOfRawData, t.StartAddressOfRawData);
    p.set_tls(t);
    expect_rejected(p, "EndAddressOfRawData precedes StartAddressOfRawData");
}

TEST_F(M11TlsRules, TotalAbove64KiBIsRejected) {
    {
        // Patch: SizeOfZeroFill = 0x10000, so template (0x3010) + zero fill > 64 KiB.
        PeImageBytes p{polluter_};
        auto t = p.tls();
        t.SizeOfZeroFill = 0x10000u;
        p.set_tls(t);
        expect_rejected(p, "exceeds 64 KiB");
    }
    {
        // Patch: SizeOfZeroFill = 0x10000 - template + 1 (exactly one byte over the limit).
        PeImageBytes p{polluter_};
        auto t = p.tls();
        const auto raw = t.EndAddressOfRawData - t.StartAddressOfRawData;
        t.SizeOfZeroFill = static_cast<DWORD>(0x10000u - raw + 1u);
        p.set_tls(t);
        expect_rejected(p, "exceeds 64 KiB");
    }
    {
        // Control: exactly 64 KiB is accepted.
        PeImageBytes p{polluter_};
        auto t = p.tls();
        const auto raw = t.EndAddressOfRawData - t.StartAddressOfRawData;
        t.SizeOfZeroFill = static_cast<DWORD>(0x10000u - raw);
        p.set_tls(t);
        expect_base_loads(p.bytes());
    }
}

TEST_F(M11TlsRules, AlignmentAbove64BytesIsRejected) {
    {
        // Patch: Characteristics = IMAGE_SCN_ALIGN_128BYTES (0x00800000).
        PeImageBytes p{polluter_};
        auto t = p.tls();
        t.Characteristics = IMAGE_SCN_ALIGN_128BYTES;
        p.set_tls(t);
        expect_rejected(p, "alignment exceeds 64-byte");
    }
    {
        // Patch: Characteristics = IMAGE_SCN_ALIGN_8192BYTES (0x00E00000).
        PeImageBytes p{polluter_};
        auto t = p.tls();
        t.Characteristics = IMAGE_SCN_ALIGN_8192BYTES;
        p.set_tls(t);
        expect_rejected(p, "alignment exceeds 64-byte");
    }
    {
        // Patch: Characteristics alignment field = 0xF (no valid IMAGE_SCN_ALIGN_* value).
        PeImageBytes p{polluter_};
        auto t = p.tls();
        t.Characteristics = 0x00F00000u;
        p.set_tls(t);
        expect_rejected(p, "alignment bits out of valid range");
    }
    {
        // Control: IMAGE_SCN_ALIGN_64BYTES is accepted.
        PeImageBytes p{polluter_};
        auto t = p.tls();
        t.Characteristics = IMAGE_SCN_ALIGN_64BYTES;
        p.set_tls(t);
        expect_base_loads(p.bytes());
    }
}

TEST_F(M11TlsRules, AddressOfIndexOutsideWritableDataIsRejected) {
    {
        // Patch: AddressOfIndex -> offset 0x8 of .rdata (read-only).
        PeImageBytes p{polluter_};
        const auto rdata = p.section(".rdata");
        ASSERT_TRUE(rdata.has_value());
        auto t = p.tls();
        t.AddressOfIndex = base_ + rdata->VirtualAddress + 8u;
        p.set_tls(t);
        expect_rejected(p, "AddressOfIndex must reside in a writable");
    }
    {
        // Patch: AddressOfIndex -> offset 0x8 of .text (executable).
        PeImageBytes p{polluter_};
        const auto text = p.section(".text");
        ASSERT_TRUE(text.has_value());
        auto t = p.tls();
        t.AddressOfIndex = base_ + text->VirtualAddress + 8u;
        p.set_tls(t);
        expect_rejected(p, "AddressOfIndex must reside in a writable");
    }
    {
        // Patch: AddressOfIndex -> beyond SizeOfImage.
        PeImageBytes p{polluter_};
        auto t = p.tls();
        t.AddressOfIndex = base_ + p.size_of_image() + 0x40u;
        p.set_tls(t);
        expect_rejected(p, "AddressOfIndex must reside in a writable");
    }
}

TEST_F(M11TlsRules, CallbackOutsideExecutableSectionsIsRejected) {
    // Base: payload_m7_static_tls.dll, whose TLS directory has one callback (tls_callback_primary
    // in .text) followed by a null terminator.
    PeImageBytes base{m7_};
    ASSERT_TRUE(base.valid());
    const auto bt = base.tls();
    ASSERT_NE(bt.AddressOfCallBacks, 0u);
    const std::uint64_t cb_array_rva = bt.AddressOfCallBacks - base.image_base();
    const std::uint64_t first_cb = base.read_u64_at_rva(cb_array_rva);
    const auto text = base.section(".text");
    ASSERT_TRUE(text.has_value());
    ASSERT_TRUE(base.section_containing(first_cb - base.image_base()).has_value());
    ASSERT_EQ(base.section_containing(first_cb - base.image_base())->VirtualAddress, text->VirtualAddress);
    {
        // Patch: callback[0] -> offset 0x10 of .rdata (read-only data).
        PeImageBytes p{m7_};
        const auto rdata = p.section(".rdata");
        ASSERT_TRUE(rdata.has_value());
        p.write_u64_at_rva(cb_array_rva, p.image_base() + rdata->VirtualAddress + 0x10u);
        expect_rejected(p, "callback VA does not target an ExecuteRead section");
    }
    {
        // Patch: callback[0] -> offset 0 of .data (writable data).
        PeImageBytes p{m7_};
        const auto data = p.section(".data");
        ASSERT_TRUE(data.has_value());
        p.write_u64_at_rva(cb_array_rva, p.image_base() + data->VirtualAddress);
        expect_rejected(p, "callback VA does not target an ExecuteRead section");
    }
    {
        // Patch: callback[0] -> beyond SizeOfImage.
        PeImageBytes p{m7_};
        p.write_u64_at_rva(cb_array_rva, p.image_base() + p.size_of_image() + 0x10u);
        expect_rejected(p, "callback VA does not target an ExecuteRead section");
    }
    {
        // Patch: AddressOfCallBacks -> beyond SizeOfImage (array itself outside the image).
        PeImageBytes p{m7_};
        auto t = p.tls();
        t.AddressOfCallBacks = p.image_base() + p.size_of_image() + 0x10u;
        p.set_tls(t);
        expect_rejected(p, "AddressOfCallBacks out of image bounds");
    }
}

// ---- Item 2 + Milestone 4 payload: donor-slot zeroing ----------------------------------------------

struct SlotProbe {
    std::uint32_t slot{0};
    std::uint64_t block_bytes{0};
};

[[nodiscard]] std::optional<SlotProbe> slot_of(exec::ModuleLoader& loader, ModuleHandle mod) {
    const auto info = loader.query_module(mod);
    if (!info.has_value() || !info->has_static_tls) {
        return std::nullopt;
    }
    const auto slot = StaticTlsSlotBank::instance().slot_index_for_os_tls_index(info->assigned_tls_index);
    if (!slot.has_value()) {
        return std::nullopt;
    }
    return SlotProbe{*slot, StaticTlsSlotBank::instance().slot_block_bytes(*slot)};
}

// Copies the calling thread's donor block for `slot` (host read of memory the guest addresses).
[[nodiscard]] std::vector<std::uint8_t> snapshot_block(const SlotProbe& probe) {
    const auto* p = static_cast<const std::uint8_t*>(StaticTlsSlotBank::instance().current_thread_block(probe.slot));
    if (p == nullptr) {
        return {};
    }
    return std::vector<std::uint8_t>(p, p + probe.block_bytes);
}

// Index of the first non-zero byte of `block` in [from, block.size()) outside [skip_lo, skip_hi).
[[nodiscard]] std::optional<std::size_t> first_nonzero(const std::vector<std::uint8_t>& block, std::size_t from,
                                                       std::size_t skip_lo = 0, std::size_t skip_hi = 0) {
    for (std::size_t i = from; i < block.size(); ++i) {
        if (i >= skip_lo && i < skip_hi) {
            continue;
        }
        if (block[i] != 0u) {
            return i;
        }
    }
    return std::nullopt;
}

// payload_tls_static_rejected.dll: 8-byte template 0x1122334455667788, SizeOfZeroFill 16 (24-byte
// block); pz_static_tls_entry(x) does `g_static_tls_var += x; return g_static_tls_var;` with
// g_static_tls_var addressed outside its own block. The offset depends on how the payload was
// linked (0x100 in the release build ADR-060 measured, 0x1D8 in the debug configuration), so the
// test discovers it from the first call: the only non-zero 8-byte value beyond the module block.
constexpr std::size_t kM4BlockBytes = 24u;
// g_fill of the polluter covers block offsets [0x10, 0x3010).
constexpr std::size_t kPolluterFillBegin = 0x10u;
constexpr std::size_t kPolluterFillEnd = 0x3010u;

// Offset of the only 8-aligned u64 equal to `value` in [kM4BlockBytes, block end), or nullopt.
[[nodiscard]] std::optional<std::size_t> find_unique_u64(const std::vector<std::uint8_t>& block, std::uint64_t value) {
    std::optional<std::size_t> found{};
    for (std::size_t off = kM4BlockBytes; off + 8u <= block.size(); off += 8u) {
        std::uint64_t v = 0;
        std::memcpy(&v, block.data() + off, sizeof(v));
        if (v == value) {
            if (found.has_value()) {
                return std::nullopt;
            }
            found = off;
        }
    }
    return found;
}

// Template at 0, zeros everywhere else except the 8-byte variable at `var_offset` (none if nullopt).
void expect_m4_block(const std::vector<std::uint8_t>& block, std::optional<std::size_t> var_offset,
                     std::uint64_t var_value, const char* where) {
    ASSERT_GE(block.size(), 0x10000u) << where;
    std::uint64_t head = 0;
    std::memcpy(&head, block.data(), sizeof(head));
    EXPECT_EQ(head, 0x1122334455667788ULL) << where;
    std::size_t skip_lo = 0;
    std::size_t skip_hi = 0;
    if (var_offset.has_value()) {
        ASSERT_LE(*var_offset + 8u, block.size()) << where;
        std::uint64_t var = 0;
        std::memcpy(&var, block.data() + *var_offset, sizeof(var));
        EXPECT_EQ(var, var_value) << where;
        skip_lo = *var_offset;
        skip_hi = *var_offset + 8u;
    }
    const auto nz = first_nonzero(block, 8u, skip_lo, skip_hi);
    EXPECT_FALSE(nz.has_value()) << where << ": non-zero byte at block offset 0x" << std::hex << nz.value_or(0);
}

[[nodiscard]] bool all_bytes_equal(const std::uint8_t* p, std::size_t lo, std::size_t hi, std::uint8_t v) {
    for (std::size_t i = lo; i < hi; ++i) {
        if (p[i] != v) {
            return false;
        }
    }
    return true;
}

TEST(M11TlsSlotZeroing, MilestoneFourPayloadLoadsAndItsOutOfBlockAccessReadsZeros) {
    const auto m4 = read_payload(kM4TlsDll);
    const auto polluter = read_payload(kPolluterDll);
    ASSERT_FALSE(m4.empty());
    ASSERT_FALSE(polluter.empty());

    // The Milestone 4 payload's template is mid-section in .rdata; under ADR-060 it is well formed.
    {
        PeImageBytes p{m4};
        ASSERT_TRUE(p.valid());
        const auto t = p.tls();
        const auto rdata = p.section(".rdata");
        ASSERT_TRUE(rdata.has_value());
        EXPECT_GT(t.StartAddressOfRawData - p.image_base(), rdata->VirtualAddress);
        EXPECT_EQ(t.EndAddressOfRawData - t.StartAddressOfRawData + t.SizeOfZeroFill, kM4BlockBytes);
        const auto parsed = exec::parse_pe_image(m4);
        ASSERT_TRUE(parsed.has_value());
        EXPECT_TRUE(parsed->tls.well_formed_for_static_tls) << parsed->tls.tls_rejection_reason;
        EXPECT_TRUE(parsed->features.supported_for_execution);
        EXPECT_EQ(parsed->tls.total_tls_bytes, kM4BlockBytes);
    }

    LoaderEnv env;
    ASSERT_NE(env.loader, nullptr);
    const std::uint32_t slots_before = leased_slots();

    // --- Module A (polluter) writes non-zero data across the donor slot on two threads. ---
    auto mod_a = env.loader->load_module(polluter, env.imports);
    ASSERT_TRUE(mod_a.has_value()) << mod_a.error().message;
    const auto probe_a = slot_of(*env.loader, *mod_a);
    ASSERT_TRUE(probe_a.has_value());
    ASSERT_GE(probe_a->block_bytes, exec::kStaticTlsMaxTemplateBytes);
    const auto pollute = env.loader->resolve_export(*mod_a, "pz_m11_tls_pollute");
    ASSERT_TRUE(pollute.has_value());

    // Main thread: the guest fills its g_fill[0x3000] at block offsets [0x10, 0x3010) with 0xA5;
    // the test then also writes 0xEE over the rest of the donor block, standing in for an earlier
    // module's out-of-block writes. No byte of the donor block beyond 0x10 is zero.
    {
        auto r = env.engine->invoke_seh_guarded(*mod_a, *pollute, 0xA5u, 0u);
        ASSERT_TRUE(r.has_value());
        ASSERT_FALSE(r->faulted);
        auto* block = static_cast<std::uint8_t*>(StaticTlsSlotBank::instance().current_thread_block(probe_a->slot));
        ASSERT_NE(block, nullptr);
        EXPECT_EQ(r->return_value, reinterpret_cast<std::uintptr_t>(block) + 0x10u);
        EXPECT_TRUE(all_bytes_equal(block, kPolluterFillBegin, kPolluterFillEnd, 0xA5u));
        std::memset(block + kPolluterFillEnd, 0xEE, static_cast<std::size_t>(probe_a->block_bytes) - kPolluterFillEnd);
    }

    // Worker thread W stays alive across A's unload and B's load (slow path on both modules).
    std::atomic<int> step{0};
    std::atomic<int> worker_done{0};
    std::uint64_t w_pollute_ret = 0;
    std::uint64_t w_m4_first = 0;
    std::uint64_t w_m4_second = 0;
    bool w_pollute_ok = false;
    bool w_m4_ok = false;
    std::vector<std::uint8_t> w_block_after_pollute{};
    std::vector<std::uint8_t> w_block_after_m4{};
    std::optional<ModuleHandle> mod_b_for_worker{};
    std::optional<core::GuestVirtAddr> entry_b_for_worker{};
    std::thread worker([&] {
        auto r = env.engine->invoke_seh_guarded(*mod_a, *pollute, 0x3Cu, 0u);
        w_pollute_ok = r.has_value() && !r->faulted;
        w_pollute_ret = w_pollute_ok ? r->return_value : 0u;
        if (auto* block = static_cast<std::uint8_t*>(StaticTlsSlotBank::instance().current_thread_block(probe_a->slot));
            block != nullptr) {
            std::memset(block + kPolluterFillEnd, 0x77, static_cast<std::size_t>(probe_a->block_bytes) - kPolluterFillEnd);
        }
        w_block_after_pollute = snapshot_block(*probe_a);
        worker_done.store(1);
        while (step.load() < 1) {
            std::this_thread::yield();
        }
        if (mod_b_for_worker.has_value() && entry_b_for_worker.has_value()) {
            auto r1 = env.engine->invoke_seh_guarded(*mod_b_for_worker, *entry_b_for_worker, 7u, 0u);
            auto r2 = env.engine->invoke_seh_guarded(*mod_b_for_worker, *entry_b_for_worker, 1u, 0u);
            w_m4_ok = r1.has_value() && !r1->faulted && r2.has_value() && !r2->faulted;
            w_m4_first = r1.has_value() ? r1->return_value : 0u;
            w_m4_second = r2.has_value() ? r2->return_value : 0u;
            w_block_after_m4 = snapshot_block(*probe_a);
        }
        worker_done.store(2);
    });
    while (worker_done.load() < 1) {
        std::this_thread::yield();
    }
    ASSERT_TRUE(w_pollute_ok);
    ASSERT_EQ(w_block_after_pollute.size(), probe_a->block_bytes);
    EXPECT_TRUE(all_bytes_equal(w_block_after_pollute.data(), kPolluterFillBegin, kPolluterFillEnd, 0x3Cu));
    EXPECT_TRUE(all_bytes_equal(w_block_after_pollute.data(), kPolluterFillEnd,
                                static_cast<std::size_t>(probe_a->block_bytes), 0x77u));
    EXPECT_NE(w_pollute_ret, 0u);

    // --- Unload A; load the Milestone 4 payload B, which is leased the same donor slot. ---
    ASSERT_TRUE(env.loader->unload_module(*mod_a).has_value());
    auto mod_b = env.loader->load_module(m4, env.imports);
    ASSERT_TRUE(mod_b.has_value()) << mod_b.error().message;
    const auto probe_b = slot_of(*env.loader, *mod_b);
    ASSERT_TRUE(probe_b.has_value());
    ASSERT_EQ(probe_b->slot, probe_a->slot) << "the Milestone 4 payload must reuse the polluted donor slot";
    const auto info_b = env.loader->query_module(*mod_b);
    ASSERT_TRUE(info_b.has_value());
    EXPECT_EQ(info_b->total_tls_bytes, kM4BlockBytes);
    const auto entry_b = env.loader->resolve_export(*mod_b, "pz_static_tls_entry");
    ASSERT_TRUE(entry_b.has_value());

    // Loading thread (block initialized by load_module): template, zero fill, and zeros up to the
    // end of the donor block - the 0xA5/0xEE bytes left by A and by the test are gone.
    expect_m4_block(snapshot_block(*probe_b), std::nullopt, 0u, "main thread after load_module");
    std::optional<std::size_t> var_offset{};
    {
        auto r1 = env.engine->invoke_seh_guarded(*mod_b, *entry_b, 5u, 0u);
        ASSERT_TRUE(r1.has_value());
        ASSERT_FALSE(r1->faulted);
        EXPECT_EQ(r1->return_value, 5u) << "out-of-block access must read zero";
        // Where the payload's code actually wrote: outside its 24-byte block, inside the range A
        // had filled with 0xA5 (so a stale read would have returned a non-5 value).
        var_offset = find_unique_u64(snapshot_block(*probe_b), 5u);
        ASSERT_TRUE(var_offset.has_value());
        EXPECT_GE(*var_offset, kM4BlockBytes);
        EXPECT_GE(*var_offset, kPolluterFillBegin);
        EXPECT_LE(*var_offset + 8u, kPolluterFillEnd);
        auto r2 = env.engine->invoke_seh_guarded(*mod_b, *entry_b, 3u, 0u);
        ASSERT_TRUE(r2.has_value());
        EXPECT_EQ(r2->return_value, 8u);
        expect_m4_block(snapshot_block(*probe_b), var_offset, 8u, "main thread after two calls");
    }

    // Worker W: first call into B on this thread re-initializes the slot (slow path) - A's 0x3C
    // and the 0x77 tail are gone; W's copy is independent of the main thread's.
    mod_b_for_worker = *mod_b;
    entry_b_for_worker = *entry_b;
    step.store(1);
    worker.join();
    ASSERT_EQ(worker_done.load(), 2);
    EXPECT_TRUE(w_m4_ok);
    EXPECT_EQ(w_m4_first, 7u) << "out-of-block access must read zero after slot reuse";
    EXPECT_EQ(w_m4_second, 8u);
    ASSERT_EQ(w_block_after_m4.size(), probe_b->block_bytes);
    expect_m4_block(w_block_after_m4, var_offset, 8u, "worker thread after slot reuse");

    // Fresh thread F: its donor block starts as the donor DLL's own template (non-zero sentinel
    // bytes). First use of B on F must zero everything beyond B's block.
    std::vector<std::uint8_t> f_before{};
    std::vector<std::uint8_t> f_after{};
    std::uint64_t f_ret = 0;
    bool f_ok = false;
    std::thread fresh([&] {
        f_before = snapshot_block(*probe_b);
        auto r = env.engine->invoke_seh_guarded(*mod_b, *entry_b, 9u, 0u);
        f_ok = r.has_value() && !r->faulted;
        f_ret = f_ok ? r->return_value : 0u;
        f_after = snapshot_block(*probe_b);
    });
    fresh.join();
    ASSERT_EQ(f_before.size(), probe_b->block_bytes);
    EXPECT_TRUE(first_nonzero(f_before, kM4BlockBytes).has_value())
        << "a fresh thread's donor block should still hold the donor's own template bytes";
    EXPECT_TRUE(f_ok);
    EXPECT_EQ(f_ret, 9u);
    expect_m4_block(f_after, var_offset, 9u, "fresh thread after first use");

    // The main thread's copy was not touched by W or F.
    expect_m4_block(snapshot_block(*probe_b), var_offset, 8u, "main thread after other threads ran");

    ASSERT_TRUE(env.loader->unload_module(*mod_b).has_value());
    EXPECT_EQ(leased_slots(), slots_before);
}

TEST(M11TlsSlotZeroing, EveryFirstUseZeroesTheWholeDonorBlockBeyondTheModuleBlock) {
    const auto polluter = read_payload(kPolluterDll);
    ASSERT_FALSE(polluter.empty());
    LoaderEnv env;
    ASSERT_NE(env.loader, nullptr);

    auto mod = env.loader->load_module(polluter, env.imports);
    ASSERT_TRUE(mod.has_value()) << mod.error().message;
    const auto probe = slot_of(*env.loader, *mod);
    ASSERT_TRUE(probe.has_value());
    const auto info = env.loader->query_module(*mod);
    ASSERT_TRUE(info.has_value());
    const std::size_t total = static_cast<std::size_t>(info->total_tls_bytes);
    ASSERT_EQ(total, 0x3010u);
    const auto read_fill = env.loader->resolve_export(*mod, "pz_m11_tls_read_fill");
    ASSERT_TRUE(read_fill.has_value());

    std::vector<std::uint8_t> before{};
    std::vector<std::uint8_t> after{};
    std::uint64_t fill0 = 0;
    std::uint64_t fill1 = 0;
    std::thread t([&] {
        before = snapshot_block(*probe);
        // Before this thread's first use of the module, fill its whole donor block with 0x99:
        // stale bytes the initialization must replace (template) or zero (everything else).
        if (auto* block = static_cast<std::uint8_t*>(StaticTlsSlotBank::instance().current_thread_block(probe->slot));
            block != nullptr) {
            std::memset(block, 0x99, static_cast<std::size_t>(probe->block_bytes));
        }
        auto r0 = env.engine->invoke_seh_guarded(*mod, *read_fill, 0u, 0u);
        auto r1 = env.engine->invoke_seh_guarded(*mod, *read_fill, 1u, 0u);
        fill0 = r0.has_value() ? r0->return_value : 0xDEADu;
        fill1 = r1.has_value() ? r1->return_value : 0xDEADu;
        after = snapshot_block(*probe);
    });
    t.join();
    ASSERT_EQ(after.size(), probe->block_bytes);
    // Template laid out at offset 0 exactly as on Windows: _tls_start (8 x 0x5A), padding, g_fill.
    for (std::size_t i = 0; i < 8u; ++i) {
        EXPECT_EQ(after[i], 0x5Au) << i;
    }
    EXPECT_EQ(fill0, 0xC7u);
    EXPECT_EQ(fill1, 0u);
    EXPECT_EQ(after[0x10], 0xC7u);
    EXPECT_EQ(after[0x11], 0u);
    // A fresh thread's block holds the donor DLL's own template (its 16-byte sentinel).
    EXPECT_TRUE(first_nonzero(before, 0u).has_value());
    // Padding [8, 0x10), g_fill[1..] (zero in the template) and every byte beyond the module block.
    EXPECT_FALSE(first_nonzero(after, 8u, 0x10u, 0x11u).has_value());
    const auto nz = first_nonzero(after, total);
    EXPECT_FALSE(nz.has_value()) << "non-zero byte at donor block offset 0x" << std::hex << nz.value_or(0);

    ASSERT_TRUE(env.loader->unload_module(*mod).has_value());
}

}  // namespace
}  // namespace pz::m11::tls_tests
