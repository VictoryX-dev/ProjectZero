// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Test-side synthesizer of large, valid PE32+ AMD64 executables, written from the public PE/COFF
// specification and the public x64 exception-handling (UNWIND_INFO) description. No bytes come
// from any existing executable: every header field, instruction and table entry is encoded here.
//
// Image layout (SectionAlignment 0x1000, FileAlignment 0x200, sections contiguous in RVA space):
//   headers  DOS header, "PE\0\0", COFF header, PE32+ optional header (16 data directories), section table
//   .text    function 0 (leaf), 1 (non-leaf caller), 2 (non-leaf entry point), 3 .. N-2 (leaf),
//            N-1 (last; leaf that faults when its first argument is 0)
//   .rdata   the UNWIND_INFO records (one shared by every leaf, one for each non-leaf) and, when asked
//            for, an import of KERNEL32.dll!ExitProcess (descriptor, lookup table, IAT, hint/name, name)
//   .pdata   one RUNTIME_FUNCTION per function, sorted and non-overlapping
//   .data    relocation_count 64-bit pointers, pointer j holding ImageBase + RVA of function j % N
//   .reloc   one IMAGE_BASE_RELOCATION block per 4 KiB page of .data, one DIR64 entry per pointer
//            (padded with an ABSOLUTE entry to keep every block 32-bit aligned)
//
// Functions:
//   leaf i      mov eax, value(i) ; ret                          -> value(i)
//   last        mov eax, value(N-1) ; test rcx, rcx ; jnz done ; mov eax, [rcx] ; done: ret
//               -> value(N-1) when rcx != 0, an access violation reading address 0 when rcx == 0
//   caller (1)  push rbx ; sub rsp, 20h ; mov rbx, rcx ; call last ; add eax, value(1) ;
//               add rsp, 20h ; pop rbx ; ret                     -> value(N-1) + value(1)
//               (UNWIND_INFO: SizeOfProlog 5, UWOP_ALLOC_SMALL 20h at 5, UWOP_PUSH_NONVOL rbx at 1)
//   entry (2)   sub rsp, 28h ; mov ecx, 1 ; call last ; movzx ecx, al ;
//               with the import:    call [rip + IAT(ExitProcess)] ; int3
//               without the import: add rsp, 28h ; ret            -> value(N-1) & 0xFF
//               (UNWIND_INFO: SizeOfProlog 4, UWOP_ALLOC_SMALL 28h at 4)
//
// Deterministic, no file I/O, one pass over a pre-sized buffer.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace pz::exec::test {

struct LargePeSpec {
    std::uint32_t function_count{16};    // >= 4
    std::uint32_t relocation_count{0};   // pointers in .data, each covered by one DIR64 relocation
    std::uint64_t image_base{0x1'4000'0000ULL};
    bool import_exit_process{false};     // entry point ends the process through KERNEL32.dll!ExitProcess
};

struct LargePeImage {
    std::vector<std::byte> bytes{};

    std::uint64_t image_base{0};
    std::uint32_t size_of_image{0};
    std::uint32_t function_count{0};
    std::uint32_t relocation_count{0};
    bool imports_exit_process{false};

    std::uint32_t text_rva{0};
    std::uint32_t rdata_rva{0};
    std::uint32_t pdata_rva{0};
    std::uint32_t pdata_size{0};
    std::uint32_t data_rva{0};
    std::uint32_t reloc_rva{0};
    std::uint32_t reloc_size{0};

    std::uint32_t pdata_file_offset{0};
    std::uint32_t pdata_raw_size{0};
    std::uint32_t reloc_file_offset{0};
    std::uint32_t optional_header_file_offset{0};
    std::uint32_t section_table_file_offset{0};
    std::uint16_t section_count{0};

    static constexpr std::uint32_t kCallerIndex = 1u;
    static constexpr std::uint32_t kEntryIndex = 2u;
    [[nodiscard]] std::uint32_t last_index() const noexcept { return function_count - 1u; }

    // Value returned by leaf function i (and by the last function when its argument is not 0).
    [[nodiscard]] static constexpr std::uint32_t value_of(std::uint32_t index) noexcept {
        return index * 0x9E37'79B1u + 0x0001'2345u;
    }
    // Value returned by the caller when its argument is not 0.
    [[nodiscard]] std::uint32_t caller_value() const noexcept {
        return value_of(last_index()) + value_of(kCallerIndex);
    }
    // Exit code of the entry point (ExitProcess argument, or its return value without the import).
    [[nodiscard]] std::uint32_t entry_exit_code() const noexcept { return value_of(last_index()) & 0xFFu; }

    [[nodiscard]] std::uint32_t function_rva(std::uint32_t index) const noexcept;
    [[nodiscard]] std::uint32_t function_end_rva(std::uint32_t index) const noexcept;
    [[nodiscard]] std::uint32_t entry_point_rva() const noexcept { return function_rva(kEntryIndex); }

    [[nodiscard]] std::uint32_t data_pointer_rva(std::uint32_t j) const noexcept { return data_rva + 8u * j; }
    [[nodiscard]] std::uint32_t data_pointer_target_rva(std::uint32_t j) const noexcept {
        return function_rva(j % function_count);
    }

    // File offset of RUNTIME_FUNCTION i, and of data directory `index` in the optional header.
    [[nodiscard]] std::size_t pdata_entry_file_offset(std::uint32_t i) const noexcept {
        return static_cast<std::size_t>(pdata_file_offset) + 12u * static_cast<std::size_t>(i);
    }
    [[nodiscard]] std::size_t data_directory_file_offset(std::uint32_t index) const noexcept {
        return static_cast<std::size_t>(optional_header_file_offset) + 112u + 8u * static_cast<std::size_t>(index);
    }

    [[nodiscard]] std::uint32_t read_u32(std::size_t file_offset) const noexcept;
    void write_u32(std::size_t file_offset, std::uint32_t value) noexcept;
};

[[nodiscard]] LargePeImage build_large_pe(const LargePeSpec& spec);

// Deliberately malformed variants of a built image (section D of the loader scalability work).
enum class LargePeDefect {
    PdataSizeNotMultipleOf12,    // exception directory size - 4
    PdataPastSection,            // exception directory runs past the .pdata section's raw data
    PdataPastFile,               // file truncated in the middle of the .pdata raw data
    PdataEndBeyondImage,         // RUNTIME_FUNCTION[index].EndAddress = SizeOfImage + 16
    PdataUnsorted,               // RUNTIME_FUNCTION[index] and [index + 1] swapped
    PdataOverlapping,            // RUNTIME_FUNCTION[index].EndAddress = [index + 1].BeginAddress + 1
    PdataUnwindOutOfImage,       // RUNTIME_FUNCTION[index].UnwindData = SizeOfImage
    PdataSizeOverflows32,        // exception directory size 0xFFFFFFFC (RVA + size wraps 32 bits)
    RelocBlockPastDirectory,     // block[index].SizeOfBlock runs past the end of the directory
    RelocBlockSizeOverflows32,   // block[index].SizeOfBlock = 0xFFFFFFF8
    RelocTargetOutOfImage,       // block[index].VirtualAddress = SizeOfImage
};

// Applies `defect` at table position `index` (a RUNTIME_FUNCTION or a relocation block).
void apply_defect(LargePeImage& image, LargePeDefect defect, std::uint32_t index);

// Lays the image out as the loader maps it (headers and every section at its RVA, the rest zero),
// for direct calls of validate_unwind_metadata without a loader.
[[nodiscard]] std::vector<std::byte> map_image_flat(const LargePeImage& image);

}  // namespace pz::exec::test
