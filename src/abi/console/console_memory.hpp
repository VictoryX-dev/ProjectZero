// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// ADR-063 / ADR-064: the console memory module (xmem.dll) inside pz_abi_console (not installed).
// console_memory.cpp serves the title-facing memory calls a console title imports from xmem.dll:
// general allocation (XMemAlloc / XMemFree and the system allocator behind them), virtual memory with
// the console's flags (XMemVirtualAlloc / XMemVirtualQuery), the working-set figures of the console
// profile and memory transfer. Adapted from ReVIctory (GPL-3.0-or-later, commit 22c60db,
// crates/victory-hle/src/modules/xmem.rs); see the file comment of console_memory.cpp.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "pz/core/config.hpp"

namespace pz::exec {
class HostImportRegistry;
}

namespace pz::abi::console_memory {

inline constexpr std::string_view kMemoryModule = "xmem.dll";

struct MemoryStats {
    std::uint64_t virtual_allocations{0};    // XMemVirtualAlloc calls that handed out memory
    std::uint64_t virtual_refused{0};        // ... that failed (the host's, the guest limit's or a recorded gap's)
    std::uint64_t blocks_allocated{0};       // XMemAllocDefault blocks handed out (32-bit ones included)
    std::uint64_t blocks_open{0};            // ... the title has not freed (at exit: freed by the runtime)
    std::uint64_t allocation_hook_calls{0};  // XMemAlloc / XMemFree calls the title's own hooks served
    std::uint64_t working_set_queries{0};    // XMemGetWorkingSetStatistics calls answered
    std::uint64_t method_gap_calls{0};       // calls refused because what they ask for is not implemented
};

// One per guest process (console_runtime.cpp makes it at attach and destroys it at guest exit). At
// most one is active in the host process: the exports are context-free function pointers.
class ConsoleMemory {
public:
    ConsoleMemory(exec::HostImportRegistry* registry, core::TargetConsoleProfile profile);
    ~ConsoleMemory();
    ConsoleMemory(const ConsoleMemory&) = delete;
    ConsoleMemory& operator=(const ConsoleMemory&) = delete;

    // False if another one is active.
    [[nodiscard]] bool activate() noexcept;

    [[nodiscard]] MemoryStats stats() const;
    // "xmem.dll <call>: <what> is not implemented", first-asked order, each once (bounded).
    [[nodiscard]] std::vector<std::string> gaps() const;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

struct MemoryExport {
    std::string_view name;
    std::uintptr_t address;
};

// The xmem.dll entry points, to be registered under kMemoryModule.
[[nodiscard]] std::span<const MemoryExport> memory_exports() noexcept;

// The title-memory figures of a console profile (what XMemGetWorkingSetStatistics reports as limits).
struct TitleMemory {
    std::uint64_t title_limit{0};        // ADR-033 title-accessible budget of the profile (decimal GB)
    std::uint64_t gpu_optimal_limit{0};  // of it, the GPU-optimal part (Series X 10 GiB, Series S none)
};
[[nodiscard]] TitleMemory title_memory(core::TargetConsoleProfile profile) noexcept;

}  // namespace pz::abi::console_memory
