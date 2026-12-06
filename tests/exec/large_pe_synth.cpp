// SPDX-License-Identifier: GPL-3.0-or-later
#include "large_pe_synth.hpp"

#include <algorithm>
#include <cstring>
#include <initializer_list>
#include <stdexcept>

namespace pz::exec::test {

namespace {

constexpr std::uint32_t kSectionAlignment = 0x1000u;
constexpr std::uint32_t kFileAlignment = 0x200u;
constexpr std::uint32_t kLfanew = 0x80u;
constexpr std::uint32_t kOptionalHeaderSize = 240u;  // PE32+ with 16 data directories
constexpr std::uint32_t kSizeOfHeaders = 0x400u;
constexpr std::uint32_t kPageSize = 0x1000u;
constexpr std::uint32_t kPointersPerPage = kPageSize / 8u;

// Offsets of the code slots inside .text (see the layout in the header).
constexpr std::uint32_t kSlotFirst = 0u;
constexpr std::uint32_t kSlotCaller = 8u;
constexpr std::uint32_t kSlotEntry = 40u;
constexpr std::uint32_t kSlotBulk = 72u;  // function 3; every bulk / last slot is 8 bytes apart
constexpr std::uint32_t kLeafCodeSize = 6u;
constexpr std::uint32_t kCallerCodeSize = 24u;
constexpr std::uint32_t kEntryCodeSize = 24u;
constexpr std::uint32_t kLastCodeSize = 13u;
constexpr std::uint32_t kLastSlotSize = 16u;

// .rdata layout.
constexpr std::uint32_t kUnwindLeaf = 0u;     // 4 bytes
constexpr std::uint32_t kUnwindCaller = 4u;   // 8 bytes
constexpr std::uint32_t kUnwindEntry = 12u;   // 8 bytes
constexpr std::uint32_t kImportDescriptors = 24u;  // descriptor + null descriptor (40 bytes)
constexpr std::uint32_t kImportLookup = 64u;       // 2 x 8 bytes
constexpr std::uint32_t kImportAddress = 80u;      // 2 x 8 bytes (IAT)
constexpr std::uint32_t kImportHintName = 96u;     // hint + "ExitProcess\0"
constexpr std::uint32_t kImportDllName = 112u;     // "KERNEL32.dll\0"
constexpr std::uint32_t kRdataSizeNoImport = 20u;
constexpr std::uint32_t kRdataSizeImport = 125u;

constexpr std::uint32_t align_up32(std::uint32_t v, std::uint32_t a) {
    return (v + (a - 1u)) & ~(a - 1u);
}

std::uint64_t checked_image_extent(std::uint64_t v) {
    if (v > 0x7FFF'0000ULL) {
        throw std::length_error("synthesized PE image would exceed 2 GiB");
    }
    return v;
}

void put8(std::vector<std::byte>& b, std::size_t off, std::uint8_t v) {
    b[off] = static_cast<std::byte>(v);
}
void put16(std::vector<std::byte>& b, std::size_t off, std::uint16_t v) {
    std::memcpy(b.data() + off, &v, sizeof(v));
}
void put32(std::vector<std::byte>& b, std::size_t off, std::uint32_t v) {
    std::memcpy(b.data() + off, &v, sizeof(v));
}
void put64(std::vector<std::byte>& b, std::size_t off, std::uint64_t v) {
    std::memcpy(b.data() + off, &v, sizeof(v));
}
void put_bytes(std::vector<std::byte>& b, std::size_t off, std::initializer_list<std::uint8_t> bytes) {
    for (const std::uint8_t v : bytes) {
        b[off++] = static_cast<std::byte>(v);
    }
}
std::uint32_t get32(const std::vector<std::byte>& b, std::size_t off) {
    std::uint32_t v = 0;
    std::memcpy(&v, b.data() + off, sizeof(v));
    return v;
}

struct SectionPlan {
    const char* name{""};
    std::uint32_t virtual_size{0};
    std::uint32_t rva{0};
    std::uint32_t raw_size{0};
    std::uint32_t raw_offset{0};
    std::uint32_t characteristics{0};
};

constexpr std::uint32_t kScnCode = 0x0000'0020u;
constexpr std::uint32_t kScnInitData = 0x0000'0040u;
constexpr std::uint32_t kScnDiscardable = 0x0200'0000u;
constexpr std::uint32_t kScnExecute = 0x2000'0000u;
constexpr std::uint32_t kScnRead = 0x4000'0000u;
constexpr std::uint32_t kScnWrite = 0x8000'0000u;

std::uint32_t reloc_directory_size(std::uint32_t relocation_count) {
    const std::uint32_t full_pages = relocation_count / kPointersPerPage;
    const std::uint32_t tail = relocation_count % kPointersPerPage;
    std::uint64_t size = static_cast<std::uint64_t>(full_pages) * (8u + 2u * kPointersPerPage);
    if (tail != 0u) {
        size += 8u + 2u * (tail + (tail & 1u));
    }
    return static_cast<std::uint32_t>(checked_image_extent(size));
}

std::uint32_t function_offset(std::uint32_t index) {
    switch (index) {
        case 0u:
            return kSlotFirst;
        case 1u:
            return kSlotCaller;
        case 2u:
            return kSlotEntry;
        default:
            return kSlotBulk + 8u * (index - 3u);
    }
}

}  // namespace

std::uint32_t LargePeImage::function_rva(std::uint32_t index) const noexcept {
    return text_rva + function_offset(index);
}

std::uint32_t LargePeImage::function_end_rva(std::uint32_t index) const noexcept {
    std::uint32_t size = kLeafCodeSize;
    if (index == kCallerIndex) {
        size = kCallerCodeSize;
    } else if (index == kEntryIndex) {
        size = kEntryCodeSize;
    } else if (index == last_index()) {
        size = kLastCodeSize;
    }
    return function_rva(index) + size;
}

std::uint32_t LargePeImage::read_u32(std::size_t file_offset) const noexcept {
    std::uint32_t v = 0;
    std::memcpy(&v, bytes.data() + file_offset, sizeof(v));
    return v;
}

void LargePeImage::write_u32(std::size_t file_offset, std::uint32_t value) noexcept {
    std::memcpy(bytes.data() + file_offset, &value, sizeof(value));
}

LargePeImage build_large_pe(const LargePeSpec& spec) {
    if (spec.function_count < 4u) {
        throw std::invalid_argument("build_large_pe needs at least 4 functions");
    }
    LargePeImage img{};
    img.image_base = spec.image_base;
    img.function_count = spec.function_count;
    img.relocation_count = spec.relocation_count;
    img.imports_exit_process = spec.import_exit_process;

    const std::uint32_t n = spec.function_count;
    const std::uint32_t r = spec.relocation_count;

    // ---- plan sections ----
    const std::uint64_t text_size64 =
        checked_image_extent(std::uint64_t{kSlotBulk} + 8ULL * (std::uint64_t{n} - 4u) + kLastSlotSize);
    const std::uint64_t pdata_size64 = checked_image_extent(12ULL * n);
    const std::uint64_t data_size64 = checked_image_extent(std::max<std::uint64_t>(8ULL * r, 8ULL));
    const std::uint32_t reloc_size = r != 0u ? reloc_directory_size(r) : 0u;

    std::vector<SectionPlan> plan;
    plan.push_back({".text", static_cast<std::uint32_t>(text_size64), 0, 0, 0, kScnCode | kScnExecute | kScnRead});
    plan.push_back({".rdata", spec.import_exit_process ? kRdataSizeImport : kRdataSizeNoImport, 0, 0, 0,
                    kScnInitData | kScnRead});
    plan.push_back({".pdata", static_cast<std::uint32_t>(pdata_size64), 0, 0, 0, kScnInitData | kScnRead});
    plan.push_back({".data", static_cast<std::uint32_t>(data_size64), 0, 0, 0, kScnInitData | kScnRead | kScnWrite});
    if (r != 0u) {
        plan.push_back({".reloc", reloc_size, 0, 0, 0, kScnInitData | kScnDiscardable | kScnRead});
    }

    std::uint64_t next_rva = kSectionAlignment;
    std::uint64_t next_raw = kSizeOfHeaders;
    for (auto& s : plan) {
        s.rva = static_cast<std::uint32_t>(checked_image_extent(next_rva));
        s.raw_offset = static_cast<std::uint32_t>(checked_image_extent(next_raw));
        s.raw_size = align_up32(s.virtual_size, kFileAlignment);
        next_rva = checked_image_extent(next_rva + align_up32(s.virtual_size, kSectionAlignment));
        next_raw = checked_image_extent(next_raw + s.raw_size);
    }
    img.size_of_image = static_cast<std::uint32_t>(next_rva);
    img.text_rva = plan[0].rva;
    img.rdata_rva = plan[1].rva;
    img.pdata_rva = plan[2].rva;
    img.pdata_size = plan[2].virtual_size;
    img.pdata_file_offset = plan[2].raw_offset;
    img.pdata_raw_size = plan[2].raw_size;
    img.data_rva = plan[3].rva;
    if (r != 0u) {
        img.reloc_rva = plan[4].rva;
        img.reloc_size = reloc_size;
        img.reloc_file_offset = plan[4].raw_offset;
    }
    img.section_count = static_cast<std::uint16_t>(plan.size());
    img.optional_header_file_offset = kLfanew + 4u + 20u;
    img.section_table_file_offset = img.optional_header_file_offset + kOptionalHeaderSize;

    auto& b = img.bytes;
    b.assign(static_cast<std::size_t>(next_raw), std::byte{0});

    // ---- headers (PE/COFF specification: MS-DOS stub, signature, COFF file header, optional header) ----
    put16(b, 0x00, 0x5A4Du);  // e_magic "MZ"
    put32(b, 0x3C, kLfanew);  // e_lfanew
    put32(b, kLfanew, 0x0000'4550u);  // "PE\0\0"
    const std::size_t coff = kLfanew + 4u;
    put16(b, coff + 0, 0x8664u);  // Machine: AMD64
    put16(b, coff + 2, img.section_count);
    put16(b, coff + 16, static_cast<std::uint16_t>(kOptionalHeaderSize));
    put16(b, coff + 18, 0x0022u);  // EXECUTABLE_IMAGE | LARGE_ADDRESS_AWARE

    std::uint32_t init_data = 0;
    for (std::size_t i = 1; i < plan.size(); ++i) {
        init_data += plan[i].raw_size;
    }
    const std::size_t opt = img.optional_header_file_offset;
    put16(b, opt + 0, 0x020Bu);  // PE32+
    put8(b, opt + 2, 14u);       // linker version
    put32(b, opt + 4, plan[0].raw_size);   // SizeOfCode
    put32(b, opt + 8, init_data);          // SizeOfInitializedData
    put32(b, opt + 16, img.function_rva(LargePeImage::kEntryIndex));  // AddressOfEntryPoint
    put32(b, opt + 20, img.text_rva);      // BaseOfCode
    put64(b, opt + 24, spec.image_base);   // ImageBase
    put32(b, opt + 32, kSectionAlignment);
    put32(b, opt + 36, kFileAlignment);
    put16(b, opt + 40, 6u);  // OS version 6.0
    put16(b, opt + 48, 6u);  // subsystem version 6.0
    put32(b, opt + 56, img.size_of_image);
    put32(b, opt + 60, kSizeOfHeaders);
    put16(b, opt + 68, 3u);  // IMAGE_SUBSYSTEM_WINDOWS_CUI
    put16(b, opt + 70, 0x8160u);  // HIGH_ENTROPY_VA | DYNAMIC_BASE | NX_COMPAT | TERMINAL_SERVER_AWARE
    put64(b, opt + 72, 0x10'0000ULL);  // SizeOfStackReserve
    put64(b, opt + 80, 0x1000ULL);     // SizeOfStackCommit
    put64(b, opt + 88, 0x10'0000ULL);  // SizeOfHeapReserve
    put64(b, opt + 96, 0x1000ULL);     // SizeOfHeapCommit
    put32(b, opt + 108, 16u);          // NumberOfRvaAndSizes
    if (spec.import_exit_process) {
        put32(b, img.data_directory_file_offset(1), img.rdata_rva + kImportDescriptors);
        put32(b, img.data_directory_file_offset(1) + 4u, 40u);
        put32(b, img.data_directory_file_offset(12), img.rdata_rva + kImportAddress);
        put32(b, img.data_directory_file_offset(12) + 4u, 16u);
    }
    put32(b, img.data_directory_file_offset(3), img.pdata_rva);
    put32(b, img.data_directory_file_offset(3) + 4u, img.pdata_size);
    if (r != 0u) {
        put32(b, img.data_directory_file_offset(5), img.reloc_rva);
        put32(b, img.data_directory_file_offset(5) + 4u, img.reloc_size);
    }

    for (std::size_t i = 0; i < plan.size(); ++i) {
        const std::size_t sh = img.section_table_file_offset + 40u * i;
        std::memcpy(b.data() + sh, plan[i].name, std::strlen(plan[i].name));
        put32(b, sh + 8, plan[i].virtual_size);
        put32(b, sh + 12, plan[i].rva);
        put32(b, sh + 16, plan[i].raw_size);
        put32(b, sh + 20, plan[i].raw_offset);
        put32(b, sh + 36, plan[i].characteristics);
    }

    // ---- .text ----
    const std::size_t text = plan[0].raw_offset;
    std::fill(b.begin() + static_cast<std::ptrdiff_t>(text),
              b.begin() + static_cast<std::ptrdiff_t>(text + plan[0].raw_size), std::byte{0xCC});
    const std::uint32_t last = n - 1u;
    auto text_off = [&](std::uint32_t index) { return text + function_offset(index); };
    auto rel32 = [&](std::uint32_t from_index, std::uint32_t insn_end, std::uint32_t to_index) {
        return static_cast<std::uint32_t>(function_offset(to_index) - (function_offset(from_index) + insn_end));
    };

    for (std::uint32_t i = 0; i < n; ++i) {
        if (i == LargePeImage::kCallerIndex || i == LargePeImage::kEntryIndex || i == last) {
            continue;
        }
        const std::size_t o = text_off(i);
        put8(b, o, 0xB8u);  // mov eax, imm32
        put32(b, o + 1, LargePeImage::value_of(i));
        put8(b, o + 5, 0xC3u);  // ret
    }
    {
        const std::size_t o = text_off(last);
        put8(b, o, 0xB8u);  // mov eax, imm32
        put32(b, o + 1, LargePeImage::value_of(last));
        put_bytes(b, o + 5, {0x48, 0x85, 0xC9,   // test rcx, rcx
                             0x75, 0x02,         // jnz +2
                             0x8B, 0x01,         // mov eax, [rcx]
                             0xC3});             // ret
    }
    {
        const std::uint32_t c = LargePeImage::kCallerIndex;
        const std::size_t o = text_off(c);
        put_bytes(b, o, {0x53,                     // push rbx
                         0x48, 0x83, 0xEC, 0x20,   // sub rsp, 20h
                         0x48, 0x89, 0xCB,         // mov rbx, rcx
                         0xE8});                   // call rel32
        put32(b, o + 9, rel32(c, 13u, last));
        put8(b, o + 13, 0x05u);  // add eax, imm32
        put32(b, o + 14, LargePeImage::value_of(c));
        put_bytes(b, o + 18, {0x48, 0x83, 0xC4, 0x20,  // add rsp, 20h
                              0x5B,                    // pop rbx
                              0xC3});                  // ret
    }
    {
        const std::uint32_t e = LargePeImage::kEntryIndex;
        const std::size_t o = text_off(e);
        put_bytes(b, o, {0x48, 0x83, 0xEC, 0x28,         // sub rsp, 28h
                         0xB9, 0x01, 0x00, 0x00, 0x00,   // mov ecx, 1
                         0xE8});                         // call rel32
        put32(b, o + 10, rel32(e, 14u, last));
        put_bytes(b, o + 14, {0x0F, 0xB6, 0xC8});        // movzx ecx, al
        if (spec.import_exit_process) {
            put_bytes(b, o + 17, {0xFF, 0x15});          // call [rip + disp32]
            const std::uint32_t next_ip = img.function_rva(e) + 23u;
            put32(b, o + 19, img.rdata_rva + kImportAddress - next_ip);
            put8(b, o + 23, 0xCCu);                      // int3 (ExitProcess does not return)
        } else {
            put_bytes(b, o + 17, {0x89, 0xC8,              // mov eax, ecx
                                  0x48, 0x83, 0xC4, 0x28,  // add rsp, 28h
                                  0xC3});                  // ret
        }
    }

    // ---- .rdata: UNWIND_INFO (version 1) records and the optional import ----
    const std::size_t rd = plan[1].raw_offset;
    put_bytes(b, rd + kUnwindLeaf, {0x01, 0x00, 0x00, 0x00});
    // SizeOfProlog 5, 2 codes: [5] UWOP_ALLOC_SMALL (20h / 8 - 1 = 3), [1] UWOP_PUSH_NONVOL rbx (3).
    put_bytes(b, rd + kUnwindCaller, {0x01, 0x05, 0x02, 0x00, 0x05, 0x32, 0x01, 0x30});
    // SizeOfProlog 4, 1 code: [4] UWOP_ALLOC_SMALL (28h / 8 - 1 = 4); slot count padded to 2.
    put_bytes(b, rd + kUnwindEntry, {0x01, 0x04, 0x01, 0x00, 0x04, 0x42, 0x00, 0x00});
    if (spec.import_exit_process) {
        const std::uint32_t rv = img.rdata_rva;
        put32(b, rd + kImportDescriptors + 0, rv + kImportLookup);    // OriginalFirstThunk
        put32(b, rd + kImportDescriptors + 12, rv + kImportDllName);  // Name
        put32(b, rd + kImportDescriptors + 16, rv + kImportAddress);  // FirstThunk
        put64(b, rd + kImportLookup, rv + kImportHintName);
        put64(b, rd + kImportAddress, rv + kImportHintName);
        put16(b, rd + kImportHintName, 0u);
        std::memcpy(b.data() + rd + kImportHintName + 2u, "ExitProcess", 12u);
        std::memcpy(b.data() + rd + kImportDllName, "KERNEL32.dll", 13u);
    }

    // ---- .pdata ----
    const std::size_t pd = plan[2].raw_offset;
    for (std::uint32_t i = 0; i < n; ++i) {
        std::uint32_t unwind = img.rdata_rva + kUnwindLeaf;
        if (i == LargePeImage::kCallerIndex) {
            unwind = img.rdata_rva + kUnwindCaller;
        } else if (i == LargePeImage::kEntryIndex) {
            unwind = img.rdata_rva + kUnwindEntry;
        }
        const std::uint32_t entry[3] = {img.function_rva(i), img.function_end_rva(i), unwind};
        std::memcpy(b.data() + pd + 12u * static_cast<std::size_t>(i), entry, sizeof(entry));
    }

    // ---- .data and .reloc ----
    const std::size_t dd = plan[3].raw_offset;
    for (std::uint32_t j = 0; j < r; ++j) {
        put64(b, dd + 8u * static_cast<std::size_t>(j), spec.image_base + img.data_pointer_target_rva(j));
    }
    if (r != 0u) {
        std::size_t o = plan[4].raw_offset;
        for (std::uint32_t first = 0; first < r; first += kPointersPerPage) {
            const std::uint32_t count = std::min(kPointersPerPage, r - first);
            const std::uint32_t padded = count + (count & 1u);
            put32(b, o, img.data_rva + 8u * first);  // VirtualAddress of the page
            put32(b, o + 4, 8u + 2u * padded);       // SizeOfBlock
            for (std::uint32_t k = 0; k < count; ++k) {
                put16(b, o + 8 + 2u * k, static_cast<std::uint16_t>((10u << 12u) | (8u * k)));  // DIR64
            }
            // A padding entry stays 0: IMAGE_REL_BASED_ABSOLUTE.
            o += 8u + 2u * padded;
        }
    }

    return img;
}

void apply_defect(LargePeImage& image, LargePeDefect defect, std::uint32_t index) {
    const std::size_t pdata_dir = image.data_directory_file_offset(3);
    const std::size_t reloc_block = static_cast<std::size_t>(image.reloc_file_offset) +
                                    static_cast<std::size_t>(index) * (8u + 2u * kPointersPerPage);
    switch (defect) {
        case LargePeDefect::PdataSizeNotMultipleOf12:
            image.write_u32(pdata_dir + 4u, image.pdata_size - 4u);
            break;
        case LargePeDefect::PdataPastSection: {
            const std::uint32_t slack = image.pdata_raw_size - image.pdata_size;
            image.write_u32(pdata_dir + 4u, image.pdata_size + 12u * (slack / 12u + 1u));
            break;
        }
        case LargePeDefect::PdataPastFile:
            image.bytes.resize(static_cast<std::size_t>(image.pdata_file_offset) + image.pdata_size / 2u);
            break;
        case LargePeDefect::PdataEndBeyondImage:
            image.write_u32(image.pdata_entry_file_offset(index) + 4u, image.size_of_image + 16u);
            break;
        case LargePeDefect::PdataUnsorted: {
            std::byte tmp[12];
            std::byte* a = image.bytes.data() + image.pdata_entry_file_offset(index);
            std::memcpy(tmp, a, 12u);
            std::memcpy(a, a + 12, 12u);
            std::memcpy(a + 12, tmp, 12u);
            break;
        }
        case LargePeDefect::PdataOverlapping:
            image.write_u32(image.pdata_entry_file_offset(index) + 4u,
                            image.read_u32(image.pdata_entry_file_offset(index + 1u)) + 1u);
            break;
        case LargePeDefect::PdataUnwindOutOfImage:
            image.write_u32(image.pdata_entry_file_offset(index) + 8u, image.size_of_image);
            break;
        case LargePeDefect::PdataSizeOverflows32:
            image.write_u32(pdata_dir + 4u, 0xFFFF'FFFCu);
            break;
        case LargePeDefect::RelocBlockPastDirectory: {
            const std::uint32_t at = static_cast<std::uint32_t>(reloc_block - image.reloc_file_offset);
            image.write_u32(reloc_block + 4u, image.reloc_size - at + 8u);
            break;
        }
        case LargePeDefect::RelocBlockSizeOverflows32:
            image.write_u32(reloc_block + 4u, 0xFFFF'FFF8u);
            break;
        case LargePeDefect::RelocTargetOutOfImage:
            image.write_u32(reloc_block, image.size_of_image);
            break;
    }
}

std::vector<std::byte> map_image_flat(const LargePeImage& image) {
    std::vector<std::byte> mapped(image.size_of_image, std::byte{0});
    std::memcpy(mapped.data(), image.bytes.data(), kSizeOfHeaders);
    for (std::uint16_t i = 0; i < image.section_count; ++i) {
        const std::size_t sh = image.section_table_file_offset + 40u * i;
        const std::uint32_t vsize = get32(image.bytes, sh + 8);
        const std::uint32_t rva = get32(image.bytes, sh + 12);
        const std::uint32_t raw_size = get32(image.bytes, sh + 16);
        const std::uint32_t raw_off = get32(image.bytes, sh + 20);
        const std::size_t n = std::min<std::size_t>(std::min(vsize, raw_size),
                                                    image.bytes.size() > raw_off ? image.bytes.size() - raw_off : 0u);
        std::memcpy(mapped.data() + rva, image.bytes.data() + raw_off, n);
    }
    return mapped;
}

}  // namespace pz::exec::test
