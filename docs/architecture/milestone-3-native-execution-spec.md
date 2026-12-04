# Project Zero — Milestone 3: Native Execution & ABI Foundation Specification

> **Authority:** Lead Architect & Coordinator (Architecture Lead)
> **Baseline:** Locked tag `v0.2.0-memory-core` (`07e44e7f1dd66cbd638a484870195f780a84a84c`) and `v0.1.0-foundation-zero` (`be44ce12e3f58f56bc10e4ea315afa8e4650ce94`).
> **Status:** Binding contract for Milestone 3. Contributors **must not** redefine shared public headers, addressing invariants, W^X rules, or directory ownership boundaries without escalating to the architecture lead.

---

## 1. Baseline Preservation, Memory Modification Rules & Ownership Matrix

### 1.1 Preservation & `pz_memory` Modification Gate
- Keep all Milestone 1 (`pz_core`, `pz_platform_vm`, `pz_tests`, `pz_benchmarks`) files **100% untouched**.
- Keep the Milestone 2 CPU/GPU Coherency Gate (`ADR-012`) **explicitly OPEN** (never claim it is solved because the simulated coherency model passes tests).
- Only the **four surgical, correctness-driven Section 10 enhancements** specified in Section 3 below may be made to `pz_memory` (`physical_memory.{hpp,cpp}` and `guest_va_manager.{hpp,cpp}`). Every change must have: (a) documented technical justification in `decisions.md`, (b) dedicated regression tests, (c) independent review by independent verification, and (d) before-and-after `pz_memory_benchmarks` measurements confirming no performance regression.

### 1.2 Disjoint File & Build Directory Ownership Matrix

| Worker | Model | Owned Paths (Write Access) | Isolated Build Directories |
| :--- | :--- | :--- | :--- |

---

## 2. Core Architectural Decisions (ADR-013 through ADR-017)

1. **ADR-013 — Native Execution Addressing Contract (6 Distinct Address Concepts & `DirectIdentity` Requirement):**
   - Explicitly distinguish: (1) Guest Logical Address (`core::GuestVirtAddr`), (2) Host-Accessible CPU Pointer (`core::HostVirtAddr`), (3) Image-Relative Virtual Address (`exec::Rva`), (4) Preferred Image Base (`uint64_t` in PE optional header), (5) Actual Mapped Image Base (`GuestVirtAddr` + `HostVirtAddr`), and (6) Physical Backing Identity (`memory::PhysicalAllocationId`).
   - **Why PE Relocations Do Not Solve `ApertureRebased` Native Execution:** In `ApertureRebased` mode (`guest_va != host_va`), relocating `IMAGE_REL_BASED_DIR64` pointers to guest logical addresses causes native x86-64 dereferences to fault on the host MMU, while relocating them to host addresses silently exposes host pointers to guest code and mixes address spaces.
   - **Rule:** `ModuleLoader` **requires `AddressingMode::DirectIdentity`** (`guest_va.value() == host_va.value()`) for executable module loading and **deterministically rejects `ApertureRebased`** with `ErrorCategory::UnsupportedFeature` (`"native x86-64 execution requires DirectIdentity addressing"`). Within `DirectIdentity`, if `preferred_base` falls inside the persistent guest VA aperture and is free, map at `preferred_base` (`was_relocated = false`); otherwise, if `allow_relocation` and `.reloc` is present (and `IMAGE_FILE_RELOCS_STRIPPED` is absent), map at an available `64 KiB`-aligned guest VA inside the `DirectIdentity` aperture and relocate `DIR64` entries to `actual_guest_base` (`== actual_host_base`); if stripped or disallowed, reject deterministically!
2. **ADR-014 — Write-Then-Execute (`W^X`) Without Persistent `RWX` or Simultaneous Cross-Alias `RW + RX`:**
   - No virtual page is ever mapped `PAGE_EXECUTE_READWRITE` (`RWX`).
   - Any PE image containing a section with both `IMAGE_SCN_MEM_WRITE` and `IMAGE_SCN_MEM_EXECUTE` is rejected at parse/load time.
   - Each mapped module allocates separate per-region physical backings (headers = `ReadOnly`, `.rdata`/`.pdata`/`.reloc` = `ReadOnly`, `.data`/`.bss` = `ReadWrite`, `.text` = `PhysicalBackingDesc{.max_access = ExecuteReadWrite, .enforce_wx = true}`).
   - Under `enforce_wx = true`, `PhysicalMemoryManager` rejects `ExecuteReadWrite` views outright and forbids simultaneous active writable (`ReadWrite`) and executable (`ExecuteRead`) views across all aliases of that `PhysicalAllocationId`.
   - `ModuleLoader` populates each region via a temporary `ReadWrite` view, applies relocations and IAT fixups while non-executable, unmaps all temporary `ReadWrite` views (`writable_views == 0`), maps final views (`ReadOnly`, `ExecuteRead`, `ReadWrite`) into the module's reserved `GuestVaManager` allocation, and calls `FlushInstructionCache(GetCurrentProcess(), text_host_ptr, text_size)` before execution!
   - Document explicitly: **Native in-process execution is NOT a security sandbox**; untrusted/commercial/proprietary binaries are strictly out of scope, and native execution tests run inside disposable child processes with timeouts and `SEM_NOGPFAULTERRORBOX`.
3. **ADR-015 — Win64 ABI Verification & Boundary Discipline:**
   - Standard host-to-guest and guest-to-host calls use compiler-generated Microsoft x64 ABI calling conventions (`RCX/XMM0`, `RDX/XMM1`, `R8/XMM2`, `R9/XMM3`, 32-byte shadow space, 16-byte stack alignment prior to `CALL`, stack args `[RSP+0x28]..`, aggregate pass-by-value for 1/2/4/8-byte sizes and pass-by-pointer for other sizes).
   - Provide an auditable MASM (`ml64.exe`, `src/exec/win64_abi_verify.asm`) canary boundary `pz_abi_checked_call` with proper `.PROC`/`.ENDPROLOG` unwind directives that seeds and verifies preservation of `RBX, RBP, RDI, RSI, R12–R15`, full 128-bit `XMM6–XMM15`, and `RSP`.
   - Undocumented Xbox-specific ABI extensions remain classified `[UNKNOWN]`.
4. **ADR-016 — Dedicated Guest `ExecutionContext` & Explicit Guest TLS (Zero TEB Tampering):**
   - Per-thread runtime state uses documented `FlsAlloc` (for deterministic thread-exit teardown) maintaining a reentrant `ExecutionFrame` stack (`Host -> Guest -> Host callback -> Guest`).
   - Host TLS (`thread_local` / `Fls*`), explicit Guest Dynamic TLS (`GuestTlsStore` accessed via registered synthetic imports), and PE Static TLS (`.tls` directory / `_tls_index` / `GS:[0x58]`) are strictly distinguished.
   - Because supporting compiler-generated PE static TLS (`_tls_index`) without OS `LoadLibrary` would require mutating undocumented/loader-owned `TEB.ThreadLocalStoragePointer` arrays, `PeParser` parses `IMAGE_DIRECTORY_ENTRY_TLS` metadata while **`ModuleLoader` deterministically rejects any module with non-empty static TLS or TLS callbacks (`UnsupportedFeature`)**.
5. **ADR-017 — Unwind Lifecycle (`RtlAddFunctionTable`) & Fail-Closed Memory Pinning:**
   - Validated `.pdata` tables are registered via `RtlAddFunctionTable` at module load and deregistered via `RtlDeleteFunctionTable` at module unload.
   - Entering any guest invocation acquires a `ModuleExecutionLease` (`active_execution_count > 0` + `VaPinGuard` on the module's `VaHandle`). Unloading a module or unmapping/reprotecting a pinned `VaHandle` while `active_execution_count > 0` (including mid-callback or mid-SEH-unwind!) fails deterministically with `ErrorCategory::InvalidState`.
   - Lock Hierarchy Extension (extends `ADR-010`): `ModuleLoader` mutex sits at **Level 1.5** (above Level 2 `GuestVaManager` and Level 3 `PhysicalMemoryManager`; `UnwindRegistry` mutex sits at **Level 5.5** leaf, never calling back into `ModuleLoader` or `GuestVaManager`).

---

## 3. Section 10 `pz_memory` Hardening Specification (memory subsystem)

Only these exact, justified improvements may touch `pz_memory`:

1. **Fail-Closed `VaSegmentState::Poisoned` on Rollback Failure (`guest_va_manager.{hpp,cpp}`):**
   - Add `Poisoned = 3` to `VaSegmentState`.
   - Check the `Result`/`Status` of **every** rollback OS call (`map_section_view`, `unmap_section_view_preserve_placeholder`, `split_placeholder`, `coalesce_placeholders`, `protect_virtual`) inside `map_physical`, `unmap_slices_transactional_unlocked`, and `protect_range`.
   - If any rollback step fails (e.g., double fault injection!), mark the affected VA segment(s) `VaSegmentState::Poisoned` and mark `AllocationRecord::poisoned = true`. Any subsequent `translate`, `map_physical`, `unmap_range`, `protect_range`, `split_allocation`, or `merge_allocations` on a poisoned range/handle **must fail closed** with `ErrorCategory::InvalidState` (`"VA range is fail-closed poisoned after irrecoverable OS rollback failure"`). `~GuestVaManager` safely cleans up remaining tracked OS placeholders/views.
2. **Allocation Pinning Lease (`VaPinGuard` in `guest_va_manager.{hpp,cpp}`):**
   - Add `std::uint32_t pin_count{0}` to `AllocationRecord`, `[[nodiscard]] core::Result<VaPinGuard> pin_allocation(VaHandle handle) noexcept;`, and `[[nodiscard]] core::Result<std::uint32_t> pin_count(VaHandle handle) const noexcept;`.
   - `VaPinGuard` is move-only RAII calling `unpin_allocation(handle)` on destruction.
   - While `pin_count > 0`, `release()`, `unmap_range()`, `protect_range()`, `split_allocation()`, and `merge_allocations()` on that `VaHandle` fail deterministically with `ErrorCategory::InvalidState`.
3. **Cross-Alias `W^X` Enforcement (`physical_memory.{hpp,cpp}`):**
   - Add `bool enforce_wx{false};` to `PhysicalBackingDesc`.
   - When `enforce_wx == true`: `max_access` may be `PageAccess::ExecuteReadWrite` so the Win32 section handle permits sequential `ReadWrite` staging followed by `ExecuteRead` mapping, **but** `PhysicalMemoryManager` rejects `PageAccess::ExecuteReadWrite` views (`PermissionDenied`) and tracks `writable_view_count` + `executable_view_count`, rejecting any view registration or protection change that would result in `writable_view_count > 0 && executable_view_count > 0` (`PermissionDenied: "W^X violation across section views"`).
4. **Windows `4 KiB` Placeholder View Granularity Support (`guest_va_manager.cpp`):**
   - On Windows 10 1803+ / Windows 11 (`Build 26300`), `VirtualFree(..., MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)` and `MapViewOfFile3(..., MEM_REPLACE_PLACEHOLDER)` support **`4 KiB` (`system_page_size()`)** `BaseAddress` and `ViewSize` (with `backing_offset` aligned to `system_page_size()` or `0` for per-section backings).
   - Relax `GuestVaManager::map_physical` and `unmap_range` target guest/host base and size checks from `64 KiB` (`alloc_gran`) to `4 KiB` (`system_page_size()`)! Verify empirically on host in unit tests (`4 KiB` `.text` at `+0x1000`, `.rdata` at `+0x2000`, `.data` at `+0x3000` inside one `64 KiB`-aligned image reservation!). If Windows `MapViewOfFile3` rejects non-64K `backing_offset`, document and enforce `64 KiB` `backing_offset` while keeping `4 KiB` `BaseAddress`/`ViewSize` (since per-section `PhysicalAllocationId` always uses `backing_offset == 0`!).

---

## 4. CMake & Build Infrastructure Contract (build & test)

1. **`cmake/CompilerWarnings.cmake` MASM/C Safety:**
   - Scope C++-specific compiler flags (`/permissive-`, `/Zc:__cplusplus`, `/EHsc`, `/clang:-Wall`, etc.) with `$<$<COMPILE_LANGUAGE:CXX>:...>` and C flags (`/W4`, `/WX`) with `$<$<COMPILE_LANGUAGE:C>:...>` so `ml64.exe` (`ASM_MASM`) never receives C/C++-only flags or `/fsanitize=address`!
2. **`CMakeLists.txt` Targets:**
   - Enable MASM: `enable_language(ASM_MASM)`.
   - **`pz_exec`** (`STATIC`, links `PUBLIC pz_core pz_platform_vm pz_memory`):
     - `src/exec/pe_parser.cpp`
     - `src/exec/host_imports.cpp`
     - `src/exec/module_loader.cpp`
     - `src/exec/security_policy.cpp`
     - `src/exec/unwind_registry.cpp`
     - `src/exec/execution_context.cpp`
     - `src/exec/win64_abi.cpp`
     - `src/exec/win64_abi_verify.asm`
     - `src/exec/execution_engine.cpp`
     - `src/exec/seh_guard.cpp`
   - **Original Synthetic Payload Targets (Built from Source in `tests/exec/payloads/`):**
     - **CRITICAL ASAN RULE:** Do **NOT** call `pz_configure_sanitizers` on freestanding `/NODEFAULTLIB` synthetic payload DLL targets (otherwise ASan injects `__asan_*` runtime imports into freestanding guest images!). Compile synthetic payload DLLs with `/GS- /Zl /Gy /Oi /O2 /Gr-` (standard Win64 ABI, no CRT security cookie dependency) and link with `/DLL /NODEFAULTLIB /NOENTRY /INCREMENTAL:NO /DYNAMICBASE /HIGHENTROPYVA /GUARD:NO /MANIFEST:NO`.
     - Build stub import library `pz_guest_imports` (`SHARED` stub from `tests/exec/payloads/pz_guest_imports_stub.c` + `.def` exporting `pz_host_add_i64`, `pz_host_mix_f64`, `pz_host_reenter_guest`, `pz_host_tls_get`, `pz_host_tls_set`, `pz_host_record_step`) so payload F links cleanly with genuine `.idata` imports against `pz_guest_imports.dll`!
     - Build progressive synthetic payload DLLs (or combined/modular DLLs covering all **A–I** cases: `payload_a_minimal`, `payload_b_args_simd`, `payload_c_globals_bss`, `payload_d_reloc` with `/BASE:0x180000000`, `payload_e_nested`, `payload_f_imports`, `payload_g_multithread_tls`, `payload_h_unwind_seh`, `payload_bad_abi` MASM clobbering `R13`/`XMM8` for negative ABI verifier testing) outputting to `${CMAKE_CURRENT_BINARY_DIR}/payloads/`. Pass `-DPZ_PAYLOAD_DIR="${CMAKE_CURRENT_BINARY_DIR}/payloads"` to `pz_exec_tests` and `pz_exec_benchmarks`!
     - Also compile equivalent host C reference functions into `pz_payload_reference` (`STATIC`) for differential verification!
   - **`pz_exec_tests`** (executable linking `pz_exec`, `pz_payload_reference`, `GTest::gtest_main`, discovered via `gtest_discover_tests(pz_exec_tests)`):
     - Supports `--pz-child-case=<case_name>` CLI mode before `InitGoogleTest` so `pz_exec_tests` can spawn disposable child instances of itself via `CreateProcessW` with timeouts (`5,000 ms`) and `SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX)` for all native execution and controlled trap tests!
     - Sources:
       - `tests/exec/child_process_harness.cpp`
       - `tests/exec/pe_parser_and_fuzzer_tests.cpp`
       - `tests/exec/module_loader_and_memory_tests.cpp`
       - `tests/exec/abi_tls_unwind_exec_tests.cpp`
   - **`pz_exec_benchmarks`** (executable linking `pz_exec`, `pz_payload_reference`):
     - `benchmarks/native_exec_bench.cpp`

---

## 5. Exact Public C++23 Header Contracts (`namespace pz::exec`)

### 5.1 `include/pz/exec/pe_parser.hpp` (memory subsystem)
```cpp
struct Rva {
    std::uint32_t value{0};
    constexpr explicit Rva(std::uint32_t v = 0) noexcept : value(v) {}
    [[nodiscard]] constexpr auto operator<=>(const Rva&) const noexcept = default;
};

struct PeDataDirectory {
    Rva virtual_address{0};
    std::uint32_t size{0};
    [[nodiscard]] constexpr bool empty() const noexcept { return virtual_address.value == 0 || size == 0; }
};

struct PeSectionDesc {
    char name[9]{};
    Rva virtual_address{0};
    std::uint32_t virtual_size{0};
    std::uint32_t raw_data_offset{0};
    std::uint32_t raw_data_size{0};
    std::uint32_t characteristics{0};
    bool readable{false};
    bool writable{false};
    bool executable{false};
};

struct PeRelocationEntry {
    Rva target_rva{0};
    std::uint8_t type{0}; // IMAGE_REL_BASED_DIR64 = 10
};

struct PeImportSymbol {
    std::string name{};
    std::uint16_t ordinal{0};
    bool by_ordinal{false};
    Rva iat_rva{0};
};

struct PeImportModule {
    std::string module_name{};
    std::vector<PeImportSymbol> symbols{};
};

struct PeExportSymbol {
    std::string name{};
    std::uint16_t ordinal{0};
    Rva target_rva{0};
    bool is_forwarded{false};
};

struct PeRuntimeFunction {
    Rva begin_rva{0};
    Rva end_rva{0};
    Rva unwind_info_rva{0};
};

struct PeTlsMetadata {
    bool present{false};
    std::uint64_t start_address_of_raw_data{0};
    std::uint64_t end_address_of_raw_data{0};
    std::uint64_t address_of_index{0};
    std::uint64_t address_of_callbacks{0};
    std::uint32_t size_of_zero_fill{0};
    bool has_callbacks{false};
};

struct PeLoadConfigMetadata {
    bool present{false};
    std::uint32_t size{0};
    std::uint64_t security_cookie_va{0};
    std::uint64_t guard_cf_check_function_pointer{0};
    std::uint32_t guard_flags{0};
};

struct PeFeatureSupport {
    bool supported_for_execution{true};
    std::string_view unsupported_reason{};
    bool relocs_stripped{false};
    bool has_relocations{false};
    bool has_imports{false};
    bool has_exports{false};
    bool has_exceptions{false};
    bool has_static_tls{false};
    bool has_tls_callbacks{false};
    bool has_delay_imports{false};
    bool has_clr_runtime{false};
    bool has_wx_section{false};
    bool has_forwarded_exports{false};
    bool has_ordinal_imports{false};
};

struct ParsedPeImage {
    std::uint64_t preferred_image_base{0};
    std::uint32_t size_of_image{0};
    std::uint32_t size_of_headers{0};
    Rva entry_point_rva{0};
    std::uint32_t section_alignment{0};
    std::uint32_t file_alignment{0};
    std::uint16_t subsystem{0};
    std::uint16_t dll_characteristics{0};
    std::array<PeDataDirectory, 16> data_directories{};
    std::vector<PeSectionDesc> sections{};
    std::vector<PeRelocationEntry> relocations{};
    std::vector<PeImportModule> imports{};
    std::vector<PeExportSymbol> exports{};
    std::vector<PeRuntimeFunction> runtime_functions{};
    PeTlsMetadata tls{};
    PeLoadConfigMetadata load_config{};
    PeFeatureSupport features{};
};

[[nodiscard]] core::Result<ParsedPeImage> parse_pe_image(std::span<const std::byte> file_bytes) noexcept;
```

### 5.2 `include/pz/exec/security_policy.hpp` (performance & architecture)
```cpp
struct ProcessMitigationReport {
    core::CapabilityState dynamic_code_prohibited{core::CapabilityState::Unknown};
    bool dynamic_code_thread_opt_out{false};
    core::CapabilityState cfg_enabled{core::CapabilityState::Unknown};
    bool cfg_export_suppression{false};
    bool cfg_strict_mode{false};
    core::CapabilityState cet_user_shadow_stack{core::CapabilityState::Unknown};
    bool cet_strict_mode{false};
    core::CapabilityState microsoft_signed_only{core::CapabilityState::Unknown};
    core::CapabilityState vbs_state{core::CapabilityState::Unknown};
};

[[nodiscard]] ProcessMitigationReport query_process_mitigations() noexcept;
[[nodiscard]] core::Status flush_instruction_cache(core::HostVirtAddr base, core::ByteSize size) noexcept;
```

### 5.3 `include/pz/exec/unwind_registry.hpp` (performance & architecture)
```cpp
struct UnwindTableTag {};
using UnwindTableHandle = core::StrongId<UnwindTableTag, std::uint64_t>;

[[nodiscard]] core::Status validate_unwind_metadata(
    std::span<const std::byte> mapped_image_bytes,
    const ParsedPeImage& parsed) noexcept;

class UnwindRegistry {
public:
    UnwindRegistry() = default;
    ~UnwindRegistry() noexcept;

    UnwindRegistry(const UnwindRegistry&) = delete;
    UnwindRegistry& operator=(const UnwindRegistry&) = delete;

    [[nodiscard]] core::Result<UnwindTableHandle> register_table(
        core::HostVirtAddr mapped_image_base,
        core::ByteSize mapped_image_size,
        std::span<const PeRuntimeFunction> functions) noexcept;

    [[nodiscard]] core::Status unregister_table(UnwindTableHandle handle) noexcept;
    [[nodiscard]] bool verify_os_lookup(core::HostVirtAddr code_address) const noexcept;
    [[nodiscard]] std::size_t active_table_count() const noexcept;
};
```

### 5.4 `include/pz/exec/host_imports.hpp` (memory subsystem)
```cpp
class HostImportRegistry {
public:
    [[nodiscard]] core::Status register_symbol(
        std::string_view module_name,
        std::string_view symbol_name,
        core::HostVirtAddr function_address);

    template <typename FnPtr>
        requires std::is_pointer_v<FnPtr>
    [[nodiscard]] core::Status register_typed(
        std::string_view module_name,
        std::string_view symbol_name,
        FnPtr fn) {
        return register_symbol(
            module_name,
            symbol_name,
            core::HostVirtAddr{reinterpret_cast<std::uintptr_t>(fn)});
    }

    [[nodiscard]] core::Result<core::HostVirtAddr> resolve(
        std::string_view module_name,
        std::string_view symbol_name) const noexcept;

    [[nodiscard]] std::size_t registered_count() const noexcept;
};
```

### 5.5 `include/pz/exec/module_loader.hpp` (memory subsystem)
```cpp
struct ModuleTag {};
using ModuleHandle = core::StrongId<ModuleTag, std::uint64_t>;

struct ModuleLoadOptions {
    bool prefer_preferred_base{true};
    core::GuestVirtAddr explicit_guest_base{0};
    bool allow_relocation{true};
};

struct LoadedSectionInfo {
    std::string name{};
    core::GuestVirtAddr guest_base{0};
    core::HostVirtAddr host_base{0};
    core::ByteSize mapped_size{0};
    platform::vm::PageAccess access{platform::vm::PageAccess::NoAccess};
    memory::PhysicalAllocationId backing_id{};
};

struct LoadedModuleInfo {
    ModuleHandle handle{};
    core::GuestVirtAddr preferred_base{0};
    core::GuestVirtAddr actual_guest_base{0};
    core::HostVirtAddr actual_host_base{0};
    core::ByteSize mapped_size{0};
    core::GuestVirtAddr entry_point{0};
    bool was_relocated{false};
    bool has_registered_unwind{false};
    std::uint32_t active_execution_count{0};
    std::vector<LoadedSectionInfo> sections{};
};

class ModuleLoader;

class ModuleExecutionLease {
public:
    ModuleExecutionLease() noexcept = default;
    ~ModuleExecutionLease() noexcept;
    ModuleExecutionLease(ModuleExecutionLease&& other) noexcept;
    ModuleExecutionLease& operator=(ModuleExecutionLease&& other) noexcept;
    ModuleExecutionLease(const ModuleExecutionLease&) = delete;
    ModuleExecutionLease& operator=(const ModuleExecutionLease&) = delete;

    [[nodiscard]] bool valid() const noexcept { return loader_ != nullptr && handle_.is_valid(); }
    [[nodiscard]] ModuleHandle module_handle() const noexcept { return handle_; }

private:
    friend class ModuleLoader;
    ModuleExecutionLease(ModuleLoader* loader, ModuleHandle handle, memory::VaPinGuard pin) noexcept;
    ModuleLoader* loader_{nullptr};
    ModuleHandle handle_{};
    memory::VaPinGuard va_pin_{};
};

class ModuleLoader {
public:
    ModuleLoader(
        memory::GuestVaManager& va_mgr,
        memory::PhysicalMemoryManager& phys_mgr,
        UnwindRegistry& unwind_registry) noexcept;
    ~ModuleLoader() noexcept;

    ModuleLoader(const ModuleLoader&) = delete;
    ModuleLoader& operator=(const ModuleLoader&) = delete;

    [[nodiscard]] core::Result<ModuleHandle> load_module(
        std::span<const std::byte> pe_file_bytes,
        const HostImportRegistry& imports,
        const ModuleLoadOptions& options = {}) noexcept;

    [[nodiscard]] core::Status unload_module(ModuleHandle handle) noexcept;

    [[nodiscard]] core::Result<core::GuestVirtAddr> resolve_export(
        ModuleHandle handle,
        std::string_view export_name) const noexcept;

    [[nodiscard]] core::Result<LoadedModuleInfo> query_module(ModuleHandle handle) const;
    [[nodiscard]] core::Result<ModuleExecutionLease> acquire_execution_lease(ModuleHandle handle) noexcept;
    [[nodiscard]] std::size_t loaded_module_count() const noexcept;

private:
    friend class ModuleExecutionLease;
    void release_execution_lease(ModuleHandle handle) noexcept;
};
```

### 5.6 `include/pz/exec/execution_context.hpp` (performance & architecture)
```cpp
struct GuestTlsSlotTag {};
using GuestTlsSlot = core::StrongId<GuestTlsSlotTag, std::uint32_t>;

class GuestTlsManager {
public:
    [[nodiscard]] core::Result<GuestTlsSlot> allocate_slot() noexcept;
    [[nodiscard]] core::Status free_slot(GuestTlsSlot slot) noexcept;
    [[nodiscard]] core::Status set_thread_value(GuestTlsSlot slot, std::uint64_t value) noexcept;
    [[nodiscard]] core::Result<std::uint64_t> get_thread_value(GuestTlsSlot slot) const noexcept;
};

struct ExecutionFrameInfo {
    ModuleHandle module{};
    core::GuestVirtAddr target_entry{0};
    std::uint32_t call_depth{0};
    core::HostVirtAddr host_stack_low{0};
    core::HostVirtAddr host_stack_high{0};
};

class ScopedExecutionFrame {
public:
    explicit ScopedExecutionFrame(ModuleHandle module, core::GuestVirtAddr target) noexcept;
    ~ScopedExecutionFrame() noexcept;
    ScopedExecutionFrame(const ScopedExecutionFrame&) = delete;
    ScopedExecutionFrame& operator=(const ScopedExecutionFrame&) = delete;

    [[nodiscard]] std::uint32_t depth() const noexcept { return depth_; }
private:
    std::uint32_t depth_{0};
};

class ExecutionContext {
public:
    [[nodiscard]] static std::uint32_t current_thread_depth() noexcept;
    [[nodiscard]] static core::Result<ExecutionFrameInfo> current_frame() noexcept;
    [[nodiscard]] static GuestTlsManager& guest_tls() noexcept;
};
```

### 5.7 `include/pz/exec/win64_abi.hpp` (performance & architecture)
```cpp
struct alignas(16) Xmm128Value {
    std::uint64_t low{0};
    std::uint64_t high{0};
    [[nodiscard]] constexpr auto operator<=>(const Xmm128Value&) const noexcept = default;
};

enum AbiViolation : std::uint32_t {
    kAbiClean         = 0,
    kAbiClobberedRbx  = 1u << 0,
    kAbiClobberedRbp  = 1u << 1,
    kAbiClobberedRdi  = 1u << 2,
    kAbiClobberedRsi  = 1u << 3,
    kAbiClobberedR12  = 1u << 4,
    kAbiClobberedR13  = 1u << 5,
    kAbiClobberedR14  = 1u << 6,
    kAbiClobberedR15  = 1u << 7,
    kAbiClobberedXmm  = 1u << 8,
    kAbiStackMismatch = 1u << 9,
};

struct AbiVerifiedCallResult {
    std::uint64_t rax{0};
    double xmm0_f64{0.0};
    std::uint32_t violations{kAbiClean};
    [[nodiscard]] constexpr bool is_clean() const noexcept { return violations == kAbiClean; }
};

[[nodiscard]] AbiVerifiedCallResult call_win64_abi_verified(
    core::HostVirtAddr target_fn,
    std::span<const std::uint64_t> integer_or_stack_args) noexcept;
```

### 5.8 `include/pz/exec/execution_engine.hpp` (performance & architecture)
```cpp
struct SehCallResult {
    bool faulted{false};
    std::uint32_t exception_code{0};
    std::uint64_t return_value{0};
    std::uint32_t unwound_frame_count{0};
    bool guest_frame_observed_in_walk{false};
};

class ExecutionEngine {
public:
    ExecutionEngine(ModuleLoader& loader, memory::GuestVaManager& va_mgr) noexcept;

    template <typename Ret, typename... Args>
    [[nodiscard]] core::Result<Ret> invoke(
        ModuleHandle module,
        core::GuestVirtAddr fn_guest_addr,
        Args... args) noexcept {
        auto lease_res = loader_.acquire_execution_lease(module);
        if (!lease_res.has_value()) {
            return std::unexpected(lease_res.error());
        }
        const auto host_res = va_mgr_.translate(
            fn_guest_addr, core::ByteSize{1}, platform::vm::PageAccess::ExecuteRead);
        if (!host_res.has_value()) {
            return std::unexpected(host_res.error());
        }
        ScopedExecutionFrame frame{module, fn_guest_addr};
        using FnType = Ret (*)(Args...);
        const auto fn = reinterpret_cast<FnType>(host_res.value().as_ptr());
        if constexpr (std::is_void_v<Ret>) {
            fn(args...);
            return core::Result<void>{};
        } else {
            return fn(args...);
        }
    }

    [[nodiscard]] core::Result<AbiVerifiedCallResult> invoke_abi_verified(
        ModuleHandle module,
        core::GuestVirtAddr fn_guest_addr,
        std::span<const std::uint64_t> args) noexcept;

    [[nodiscard]] core::Result<SehCallResult> invoke_seh_guarded(
        ModuleHandle module,
        core::GuestVirtAddr fn_guest_addr,
        std::uint64_t arg0 = 0,
        std::uint64_t arg1 = 0) noexcept;

private:
    ModuleLoader& loader_;
    memory::GuestVaManager& va_mgr_;
};
```
