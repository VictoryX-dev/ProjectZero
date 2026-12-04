# Project Zero — Milestone 2: Memory Core Architectural & Interface Specification

> **Authority:** Lead Architect & Coordinator (Architecture Lead)
> **Status:** Binding specification for Milestone 2 (*Guest Virtual Address and Physical Memory Management*). Contributors **must not** redefine shared interfaces, lock-ordering rules, ownership rules, or directory boundaries without escalating to the architecture lead.

---

## 1. Baseline Preservation & Disjoint Ownership Matrix

### 1.1 Foundation Zero Preservation Rule (Mandatory Step 0)
- **Before creating or editing any Milestone 2 build/code/doc files**, build & test must lock the clean Git baseline for Foundation Zero:
  1. Add `third_party/` to `.gitignore` so offline GoogleTest stays on disk while keeping Git history strictly Project Zero source/docs.
  2. Stage **only** the Milestone 1 Foundation Zero files (explicitly excluding `docs/architecture/milestone-2-memory-core-spec.md`), commit them on `master`/`main` , and create annotated tag `v0.1.0-foundation-zero`.
  3. Record the exact baseline commit SHA and verified toolchain (`MSVC 19.42.34436.0`, Ninja, Windows `10.0.26300`; `clang-cl` classified as **configured but unverified** on host).
- **Zero Unnecessary Restructuring:** Do **not** modify any verified Foundation Zero headers/sources (`include/pz/core/**`, `src/core/**`, `include/pz/platform/**`, `src/platform/**`), Foundation Zero tests (`tests/{checked_math_tests,core_runtime_tests,virtual_memory_tests}.cpp`), `benchmarks/foundation_bench.cpp`, `docs/architecture/foundation-zero-spec.md`, `docs/benchmarks/foundation-zero-benchmarks.md`, or `docs/verification/foundation-zero-verification.md`. All 21 Foundation Zero tests must continue passing without regression.

### 1.2 Disjoint File & Build Directory Ownership Matrix

| Worker | Model | Owned Paths (Write Access) | Isolated Build Directories |
| :--- | :--- | :--- | :--- |

---

## 2. Mandatory Architectural Decisions & Corrections (ADR-008 through ADR-012)

performance & architecture must formalize these ADRs (and update existing M1 docs/ADRs with Section 3 corrections):

1. **Section 3 Corrections to M1 Claims:**
   - **Memory Budget Accounting (`ADR-011`):** Never equate total console GDDR6 capacity (`16 GiB` Series X, `10 GiB` Series S; `1 GiB = 1,073,741,824 B` vs `1 GB = 1,000,000,000 B`) with title-accessible memory. Exact console OS/hypervisor partition sizes remain `[UNKNOWN]` unless verified from public Microsoft GDK docs and **must be runtime-configurable**. Track 8 distinct categories; **aliased mappings of an existing `PhysicalAllocationId` must never charge `committed_physical_backing_bytes` more than once**.
   - **Benchmark Interpretation Correction:** Update architecture docs to state explicitly that Foundation Zero's multi-threaded `VirtualAlloc`+touch+`VirtualFree` results empirically demonstrate poor scaling of frequent native Windows allocation operations (`[VERIFIED]`), while VBS, kernel VAD lock contention, and TLB shootdowns remain **`[INFERRED]` hypotheses** pending ETW/PMU profiling.
2. **ADR-008 — Explicit Guest-to-Host Addressing Model (No Silent Mixing):**
   - `GuestVaManager` is configured immutably at creation with `AddressingMode::DirectIdentity` (`GuestVirtAddr::value() == HostVirtAddr::value()`) or `AddressingMode::ApertureRebased` (`HostVirtAddr = host_aperture_base + (guest_va - guest_aperture_base)`).
   - `GuestVirtAddr` has no `.as_ptr()`. Host pointers are obtained **exclusively** via `GuestVaManager::translate(...) -> Result<HostVirtAddr>`. Silent `reinterpret_cast` of `GuestVirtAddr` is forbidden.
3. **ADR-009 — Guest VA Data Structure Selection:**
   - Evaluate (a) single sorted flat range vector, (b) multi-level radix page table, and (c) **cache-line-aligned partitioned sorted flat-range VMA (`K` partitions, `std::shared_mutex` per partition, sorted non-overlapping `std::vector<VaSegment>` per partition)**.
   - Adopt **(c)** for Milestone 2: avoids coarse global locks (`SRWLOCK` cache-line bouncing across Ryzen 9 9950X3D's 2 CCDs when `K >= 16`), avoids premature lock-free/ABA hazards, supports exact arbitrary page-granularity splitting/merging, and enables clean copy/undo transactional rollback. Setting `partition_count = 1` vs `16/32` allows direct empirical contention measurement.
4. **ADR-010 — Strict 6-Level Global Lock Hierarchy (Defined Prior to Implementation):**
   Every shared mutex/shared_mutex is wrapped in cache-line-aligned (`alignas(64)`) contention-instrumented locks. Acquisition must strictly follow outer-to-inner order:
   - **Level 1 (Outer):** `CoherencyTracker` shard mutex (ascending shard index). Never held across OS VM syscalls.
   - **Level 2:** `GuestVaManager` partition `ContentionSharedMutex` (strictly ascending `partition_index` when an operation spans multiple partitions).
   - **Level 3:** `PhysicalMemoryManager` shard `ContentionMutex` (ascending shard index).
   - **Level 4:** `PersistentBackingArena` central shard `ContentionMutex` (ascending shard index; thread-local cache requires zero locks).
   - **Level 5:** `RetirementManager` `ContentionMutex`. **Mandatory Invariant:** Ready reclamation callbacks (`on_reclaim`) are moved into a local stack vector and invoked **after releasing** `RetirementManager`'s lock so callbacks freeing VA/physical/arena resources (Levels 2–4) can **never** cause lock-order inversion!
   - **Level 6 (Leaf):** Atomic counters in `MemoryBudgetTracker`, `OsMemoryCallCounts`, and `DiagnosticsSystem` (acquire zero locks).
5. **ADR-012 — CPU/GPU Coherency Correctness Gate & Write-Detection Evaluation:**
   - An ownership state machine alone **cannot** detect unannounced native x86-64 CPU stores (`mov [reg], val`) to mapped guest memory.
   - Milestone 2 empirically evaluates documented Windows x86-64 mechanisms on original synthetic workloads:
     1. `MEM_WRITE_WATCH` (`GetWriteWatch` / `ResetWriteWatch`): `[VERIFIED]` low-fault kernel PTE dirty-bit harvest on private `VirtualAlloc` memory, **but `[VERIFIED]` unsupported (`ERROR_INVALID_PARAMETER`) on `CreateFileMapping2` / `MapViewOfFile3` section views!**
     2. One-shot `VirtualProtect(PAGE_READONLY -> PAGE_READWRITE)` + scoped `AddVectoredExceptionHandler` (`VEH`) write trap: `[VERIFIED]` works on **both** private memory and `MapViewOfFile3` aliased section views, catching the first native store per epoch at the cost of kernel exception + PTE/TLB update overhead.
     3. Word/SIMD dirty-page comparison against shadow/hash baseline: `[VERIFIED]` OS-call-free for small hot buffers, bandwidth-bound for large resources.
     4. PCIe Resizable BAR (`GPU_UPLOAD`): `[INFERRED]` future D3D12 option for CPU-write-only regions, unsuitable for CPU-readback regions due to uncached/WC PCIe read penalty.
   - **Documented Blocker / Gate for Production GPU Coherency (Milestone 5):** Because section-backed CPU aliases (`MapViewOfFile3`) cannot use `MEM_WRITE_WATCH`, any persistently CPU-writable + GPU-sampled aliased resource in Milestone 5 must explicitly choose between (a) scoped one-shot VEH write-trapping on GPU-cached epochs, (b) explicit command-stream invalidation where architecturally guaranteed, or (c) staging/SIMD-diff for small buffers. Milestone 2 implements the full 9-dimension deterministic CPU-side reference `CoherencyTracker` + `SimulatedGpuEngine` without premature production D3D12 coupling.

---

## 3. Win32 Section & Placeholder Invariants (`[VERIFIED]`)

memory subsystem must strictly enforce these Windows 10/11 placeholder rules in `src/memory/`:

1. **Dynamic `KernelBase.dll` Resolution:** Resolve `VirtualAlloc2`, `CreateFileMapping2`, `MapViewOfFile3`, and `UnmapViewOfFile2` dynamically from `KernelBase.dll` via `GetModuleHandleW` + `GetProcAddress` (`std::memcpy` into typed function pointers).
2. **Root Placeholder Aperture:** Reserve the persistent host aperture with `VirtualAlloc2(nullptr, nullptr, aperture_size, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, ...)`. `aperture_size` must be aligned to `system_allocation_granularity()` (`64 KiB`). Under ASan (`msvc-asan`), tests should use modest OS-chosen aperture sizes (`16 MiB`–`256 MiB`) so reservations never collide with ASan's multi-terabyte shadow memory.
3. **Exact Placeholder Matching Before `MapViewOfFile3`:**
   - `MapViewOfFile3(..., target_addr, section_offset, view_size, MEM_REPLACE_PLACEHOLDER, win32_protect, nullptr, 0)` **requires** `[target_addr, target_addr + view_size)` to already be a **single standalone placeholder** of exact size `view_size`.
   - If the enclosing free placeholder `[P_base, P_end)` is larger than `[target_addr, target_addr + view_size)`, split it first with `VirtualFree(target_addr, view_size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)` (which splits into 2 placeholders if aligned with `P_base` or `P_end`, or 3 placeholders if strictly interior!).
   - **Never** call `MEM_PRESERVE_PLACEHOLDER` when `target_addr == P_base && view_size == (P_end - P_base)` (it is already an exact standalone placeholder!).
   - Track exact standalone placeholder boundaries in partition metadata so splits and coalesces are 100% deterministic!
4. **Unmapping, Partial Unmapping & Placeholder Coalescing:**
   - Full view unmap: `UnmapViewOfFile2(GetCurrentProcess(), view_base, MEM_PRESERVE_PLACEHOLDER)` atomically restores `[view_base, view_base + view_size)` as a standalone placeholder.
   - Partial unmap of `[unmap_start, unmap_end)` inside an active mapped view `[V_base, V_end)`:
     1. Unmap `[V_base, V_end)` with `UnmapViewOfFile2(..., MEM_PRESERVE_PLACEHOLDER)`.
     2. Split the restored placeholder `[V_base, V_end)` to isolate `[V_base, unmap_start)` (left survivor, if non-empty), `[unmap_start, unmap_end)` (unmapped range), and `[unmap_end, V_end)` (right survivor, if non-empty).
     3. Re-map left survivor (at `V_section_offset`) and right survivor (at `V_section_offset + (unmap_end - V_base)`) with `MapViewOfFile3(..., MEM_REPLACE_PLACEHOLDER)`.
     4. If step 2 or 3 fails (e.g., under fault injection!), coalesce `[V_base, V_end)` back into one placeholder and re-map the original view `[V_base, V_end)` to achieve **transactional rollback** (and if recovery itself fails under catastrophic double-fault injection, transition region to an explicit poisoned/unmapped error state without corrupting metadata).
     5. Coalesce newly freed placeholder(s) with adjacent free placeholders inside the same partition using `VirtualFree(merged_base, merged_size, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS)` whenever 2+ adjacent free placeholders abut (`merged_size > single_piece_size`).
5. **Independent Alias Permissions:**
   - Create section handles via `CreateFileMapping2(INVALID_HANDLE_VALUE, nullptr, section_desired_access, section_page_protect, SEC_COMMIT, backing_size, nullptr, nullptr, 0)`:
     - When `max_access` is `ReadWrite` or `ReadOnly`: `FILE_MAP_READ | FILE_MAP_WRITE` with `PAGE_READWRITE` (allows mapping individual views as either `PAGE_READONLY` or `PAGE_READWRITE`!).
     - When `max_access` includes execute (`ExecuteRead` / `ExecuteReadWrite`): include `FILE_MAP_EXECUTE` and `PAGE_EXECUTE_READWRITE` (propagating OS/VBS error codes cleanly if denied).
6. **ASan-Safe Scoped VEH Probe:**
   - In `probe_host_write_tracking_capabilities()`, register `AddVectoredExceptionHandler(1, handler)` with `ScopeExit` guaranteeing `RemoveVectoredExceptionHandler`. Inside `handler`, **strictly check** `ExceptionCode == EXCEPTION_ACCESS_VIOLATION` AND that `ExceptionInformation[1]` (fault address) lies within the exact 4 KiB synthetic probe page `[probe_base, probe_base + page_size)`; for ALL other addresses, immediately return `EXCEPTION_CONTINUE_SEARCH` so ASan shadow faults are never intercepted!

---

## 4. CMake Target Contract (`CMakeLists.txt`)

Keep `pz_core`, `pz_platform_vm`, `pz_tests`, and `pz_benchmarks` unchanged. Add:

1. **`pz_memory`** (`STATIC` library, links `PUBLIC pz_core pz_platform_vm`):
   - `src/memory/os_memory_interface.cpp`
   - `src/memory/memory_budget.cpp`
   - `src/memory/physical_memory.cpp`
   - `src/memory/guest_va_manager.cpp`
   - `src/memory/persistent_arena.cpp`
   - `src/memory/retirement_manager.cpp`
   - `src/memory/coherency_model.cpp`
2. **`pz_memory_tests`** (executable when `PZ_BUILD_TESTS=ON`, links `PRIVATE pz_memory GTest::gtest_main`, registered via `gtest_discover_tests(pz_memory_tests)`):
   - `tests/memory/budget_and_arena_tests.cpp`
   - `tests/memory/guest_va_and_alias_tests.cpp`
   - `tests/memory/coherency_and_retirement_tests.cpp`
   - `tests/memory/randomized_model_tests.cpp`
3. **`pz_memory_benchmarks`** (executable when `PZ_BUILD_BENCHMARKS=ON` and `EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/memory_core_bench.cpp"`, links `PRIVATE pz_memory`):
   - `benchmarks/memory_core_bench.cpp`

Apply `pz_set_compiler_warnings` and `pz_configure_sanitizers` to all 3 new targets.

---

## 5. Exact Public C++23 Header & Symbol Contract (`namespace pz::memory`)

All headers live under `include/pz/memory/`. memory subsystem may add helper methods/structs provided every type and signature below is supported with exact semantics.

### 5.1 `include/pz/memory/memory_units.hpp`
```cpp
namespace pz::memory {
inline constexpr std::uint64_t kBytesPerKB  = 1'000ULL;
inline constexpr std::uint64_t kBytesPerMB  = 1'000'000ULL;
inline constexpr std::uint64_t kBytesPerGB  = 1'000'000'000ULL;
inline constexpr std::uint64_t kBytesPerKiB = 1024ULL;
inline constexpr std::uint64_t kBytesPerMiB = 1024ULL * 1024ULL;
inline constexpr std::uint64_t kBytesPerGiB = 1024ULL * 1024ULL * 1024ULL;

[[nodiscard]] constexpr core::ByteSize decimal_kb(std::uint64_t n) noexcept { return core::ByteSize{n * kBytesPerKB}; }
[[nodiscard]] constexpr core::ByteSize decimal_mb(std::uint64_t n) noexcept { return core::ByteSize{n * kBytesPerMB}; }
[[nodiscard]] constexpr core::ByteSize decimal_gb(std::uint64_t n) noexcept { return core::ByteSize{n * kBytesPerGB}; }
[[nodiscard]] constexpr core::ByteSize binary_kib(std::uint64_t n) noexcept { return core::ByteSize{n * kBytesPerKiB}; }
[[nodiscard]] constexpr core::ByteSize binary_mib(std::uint64_t n) noexcept { return core::ByteSize{n * kBytesPerMiB}; }
[[nodiscard]] constexpr core::ByteSize binary_gib(std::uint64_t n) noexcept { return core::ByteSize{n * kBytesPerGiB}; }
}
```

### 5.2 `include/pz/memory/os_memory_interface.hpp`
- `enum class OsMemoryOp : std::uint8_t { ReservePlaceholderAperture = 0, ReserveVirtual, CommitVirtual, DecommitVirtual, ReleaseVirtual, SplitPlaceholder, CoalescePlaceholders, CreateSection, CloseSection, MapSectionView, UnmapSectionView, ProtectVirtual, Count };`
- `struct OsMemoryCallCounts`: array/fields per `OsMemoryOp`, `[[nodiscard]] std::uint64_t count(OsMemoryOp op) const noexcept`, `[[nodiscard]] std::uint64_t total() const noexcept`.
- `struct LockContentionSnapshot { std::uint64_t acquisitions{0}; std::uint64_t contentions{0}; };`
- Cache-line-aligned (`alignas(64)`) `ContentionMutex` and `ContentionSharedMutex` measuring `acquisitions` and `contentions` (`try_lock()` / `try_lock_shared()` miss before blocking `lock()` / `lock_shared()`).
- `class IOsMemoryProvider`:
  - Virtual primitives for `reserve_placeholder_aperture`, `reserve_virtual`, `commit_virtual`, `decommit_virtual`, `release_virtual`, `split_placeholder`, `coalesce_placeholders`, `create_section`, `close_section`, `map_section_view`, `unmap_section_view_preserve_placeholder`, `protect_virtual`.
  - `[[nodiscard]] virtual OsMemoryCallCounts call_counts() const noexcept = 0;`
  - `virtual void reset_call_counts() noexcept = 0;`
- `class Win32OsMemoryProvider final : public IOsMemoryProvider`
- `class FaultInjectingOsMemoryProvider final : public IOsMemoryProvider`:
  - Wraps a delegate `std::shared_ptr<IOsMemoryProvider>` (defaults to `Win32OsMemoryProvider`).
  - `void fail_on_nth_call(OsMemoryOp op, std::uint64_t nth_from_one, core::Error injected_error) noexcept;`
  - `void clear_faults() noexcept;`

### 5.3 `include/pz/memory/memory_budget.hpp`
```cpp
struct MemoryBudgetConfig {
    core::ByteSize guest_physical_capacity{binary_gib(16)};
    core::ByteSize title_accessible_budget{binary_mib(13824)}; // Configurable; exact console OS split [UNKNOWN]
    core::ByteSize host_ram_limit{binary_gib(24)};
    core::ByteSize host_gpu_limit{binary_gib(16)};

    [[nodiscard]] static constexpr MemoryBudgetConfig series_x_configurable(
        core::ByteSize title_budget = binary_mib(13824)) noexcept;
    [[nodiscard]] static constexpr MemoryBudgetConfig series_s_configurable(
        core::ByteSize title_budget = binary_gib(8)) noexcept;
};

struct MemoryBudgetSnapshot {
    std::uint64_t guest_physical_capacity_bytes{0};
    std::uint64_t title_accessible_budget_bytes{0};
    std::uint64_t guest_va_reserved_bytes{0};
    std::uint64_t peak_guest_va_reserved_bytes{0};
    std::uint64_t committed_physical_backing_bytes{0};
    std::uint64_t peak_committed_physical_backing_bytes{0};
    std::uint64_t host_ram_consumption_bytes{0};
    std::uint64_t peak_host_ram_consumption_bytes{0};
    std::uint64_t host_gpu_consumption_bytes{0};
    std::uint64_t peak_host_gpu_consumption_bytes{0};
    std::uint64_t temporary_staging_bytes{0};
    std::uint64_t peak_temporary_staging_bytes{0};
    std::uint64_t aliased_mapping_bytes{0};
    std::uint64_t peak_aliased_mapping_bytes{0};
    std::uint64_t active_alias_view_count{0};
};

class MemoryBudgetTracker {
public:
    explicit MemoryBudgetTracker(const MemoryBudgetConfig& config = {}) noexcept;

    [[nodiscard]] core::Status try_reserve_guest_va(core::ByteSize bytes) noexcept;
    void release_guest_va(core::ByteSize bytes) noexcept;

    [[nodiscard]] core::Status try_charge_physical_backing(
        core::ByteSize bytes, bool charge_title_budget, bool is_host_gpu) noexcept;
    void release_physical_backing(
        core::ByteSize bytes, bool charged_title_budget, bool is_host_gpu) noexcept;

    [[nodiscard]] core::Status try_charge_host_ram(core::ByteSize bytes) noexcept;
    void release_host_ram(core::ByteSize bytes) noexcept;

    [[nodiscard]] core::Status try_charge_staging(core::ByteSize bytes) noexcept;
    void release_staging(core::ByteSize bytes) noexcept;

    void record_alias_mapping(core::ByteSize bytes) noexcept;
    void release_alias_mapping(core::ByteSize bytes) noexcept;

    [[nodiscard]] MemoryBudgetSnapshot snapshot() const noexcept;
};
```

### 5.4 `include/pz/memory/physical_memory.hpp`
```cpp
struct PhysicalAllocationTag {};
using PhysicalAllocationId = core::StrongId<PhysicalAllocationTag, std::uint64_t>;

enum class BackingDomain : std::uint8_t {
    HostRamSection = 0,
    HostGpuSimulated = 1,
    TemporaryStaging = 2,
};

struct PhysicalBackingDesc {
    core::ByteSize size{0};
    platform::vm::PageAccess max_access{platform::vm::PageAccess::ReadWrite};
    BackingDomain domain{BackingDomain::HostRamSection};
    bool charge_title_budget{true};
};

struct PhysicalBackingInfo {
    PhysicalAllocationId id{};
    core::ByteSize size{0};
    platform::vm::PageAccess max_access{platform::vm::PageAccess::NoAccess};
    BackingDomain domain{BackingDomain::HostRamSection};
    std::uint32_t active_mapping_count{0};
    bool owner_released{false};
};

class PhysicalMemoryManager {
public:
    explicit PhysicalMemoryManager(
        MemoryBudgetTracker& budget,
        std::shared_ptr<IOsMemoryProvider> os_provider = nullptr);
    ~PhysicalMemoryManager() noexcept;

    PhysicalMemoryManager(const PhysicalMemoryManager&) = delete;
    PhysicalMemoryManager& operator=(const PhysicalMemoryManager&) = delete;

    [[nodiscard]] core::Result<PhysicalAllocationId> allocate(const PhysicalBackingDesc& desc) noexcept;
    [[nodiscard]] core::Status release(PhysicalAllocationId id) noexcept;
    [[nodiscard]] core::Result<PhysicalBackingInfo> query(PhysicalAllocationId id) const noexcept;
    [[nodiscard]] std::size_t active_backing_count() const noexcept;
    [[nodiscard]] LockContentionSnapshot contention_stats() const noexcept;
};
```
*(When a `PhysicalAllocationId` has `active_mapping_count == 0`, the first view mapped in `GuestVaManager` is its primary view; every concurrent view while `active_mapping_count >= 1` is tracked as an alias via `record_alias_mapping(view_size)` and **never** re-charges `committed_physical_backing_bytes`!)*

### 5.5 `include/pz/memory/guest_va_manager.hpp`
```cpp
enum class AddressingMode : std::uint8_t {
    DirectIdentity = 0,
    ApertureRebased = 1,
};

struct VaHandle {
    std::uint64_t id{0};
    std::uint64_t generation{0};

    [[nodiscard]] constexpr bool is_valid() const noexcept { return generation != 0; }
    [[nodiscard]] constexpr auto operator<=>(const VaHandle&) const noexcept = default;
};

enum class VaSegmentState : std::uint8_t {
    Free = 0,
    ReservedUnmapped = 1,
    Mapped = 2,
};

struct VaSegmentInfo {
    core::GuestVirtAddr guest_base{0};
    core::HostVirtAddr host_base{0};
    core::ByteSize size{0};
    VaSegmentState state{VaSegmentState::Free};
    platform::vm::PageAccess access{platform::vm::PageAccess::NoAccess};
    PhysicalAllocationId backing_id{};
    core::ByteSize backing_offset{0};
    VaHandle owning_allocation{};
};

struct GuestVaConfig {
    core::ByteSize aperture_size{binary_mib(256)};
    core::GuestVirtAddr rebased_guest_base{binary_gib(4)};
    AddressingMode mode{AddressingMode::ApertureRebased};
    std::uint32_t partition_count{16};
};

struct VaReserveParams {
    core::ByteSize size{0};
    core::GuestVirtAddr fixed_guest_address{0};
    std::uint64_t alignment{0}; // defaults to system_page_size() (4 KiB) or 64 KiB as requested
};

class GuestVaManager {
public:
    [[nodiscard]] static core::Result<std::unique_ptr<GuestVaManager>> create(
        const GuestVaConfig& config,
        MemoryBudgetTracker& budget,
        PhysicalMemoryManager& physical_mgr,
        std::shared_ptr<IOsMemoryProvider> os_provider = nullptr) noexcept;

    ~GuestVaManager() noexcept;

    [[nodiscard]] AddressingMode addressing_mode() const noexcept;
    [[nodiscard]] core::GuestVirtAddr guest_aperture_base() const noexcept;
    [[nodiscard]] core::HostVirtAddr host_aperture_base() const noexcept;
    [[nodiscard]] core::ByteSize aperture_size() const noexcept;

    [[nodiscard]] core::Result<VaHandle> reserve(const VaReserveParams& params) noexcept;
    [[nodiscard]] core::Status release(VaHandle handle) noexcept;

    [[nodiscard]] core::Status map_physical(
        VaHandle handle,
        core::ByteSize allocation_offset,
        core::ByteSize size,
        PhysicalAllocationId backing_id,
        core::ByteSize backing_offset,
        platform::vm::PageAccess access) noexcept;

    [[nodiscard]] core::Status unmap_range(
        VaHandle handle,
        core::ByteSize allocation_offset,
        core::ByteSize size) noexcept;

    [[nodiscard]] core::Status protect_range(
        VaHandle handle,
        core::ByteSize allocation_offset,
        core::ByteSize size,
        platform::vm::PageAccess new_access) noexcept;

    [[nodiscard]] core::Result<VaHandle> split_allocation(
        VaHandle handle,
        core::ByteSize split_offset) noexcept;

    [[nodiscard]] core::Result<VaHandle> merge_allocations(
        VaHandle left_handle,
        VaHandle right_handle) noexcept;

    [[nodiscard]] core::Result<VaSegmentInfo> lookup(core::GuestVirtAddr guest_addr) const noexcept;
    [[nodiscard]] core::Result<VaSegmentInfo> query_allocation(VaHandle handle) const noexcept;

    [[nodiscard]] core::Result<core::HostVirtAddr> translate(
        core::GuestVirtAddr guest_addr,
        core::ByteSize size,
        platform::vm::PageAccess required_access) const noexcept;

    [[nodiscard]] LockContentionSnapshot contention_stats() const noexcept;
};
```

### 5.6 `include/pz/memory/persistent_arena.hpp`
```cpp
struct ArenaConfig {
    core::ByteSize reserve_size{binary_mib(256)};
    core::ByteSize chunk_size{binary_mib(2)};
    core::ByteSize max_thread_cache_bytes{binary_mib(1)};
    std::uint32_t shard_count{16};
};

struct ArenaBlock {
    VaHandle handle{};
    core::HostVirtAddr host_address{0};
    core::ByteSize requested_size{0};
    core::ByteSize allocated_size{0};
};

struct ArenaMetrics {
    std::uint64_t reserved_bytes{0};
    std::uint64_t committed_bytes{0};
    std::uint64_t peak_committed_bytes{0};
    std::uint64_t in_use_bytes{0};
    std::uint64_t peak_in_use_bytes{0};
    std::uint64_t free_committed_bytes{0};
    std::uint64_t thread_cache_bytes{0};
    std::uint64_t internal_fragmentation_bytes{0};
    double external_fragmentation_ratio{0.0};
    OsMemoryCallCounts os_calls{};
    LockContentionSnapshot contention{};
};

class PersistentBackingArena {
public:
    [[nodiscard]] static core::Result<std::unique_ptr<PersistentBackingArena>> create(
        const ArenaConfig& config,
        MemoryBudgetTracker& budget,
        std::shared_ptr<IOsMemoryProvider> os_provider = nullptr) noexcept;

    ~PersistentBackingArena() noexcept;

    [[nodiscard]] core::Result<ArenaBlock> allocate(
        core::ByteSize size,
        std::uint64_t alignment = 4096) noexcept;

    [[nodiscard]] core::Status deallocate(VaHandle handle) noexcept;

    void flush_current_thread_cache() noexcept;
    core::ByteSize reclaim_idle_chunks() noexcept;

    [[nodiscard]] ArenaMetrics metrics() const noexcept;
};
```

### 5.7 `include/pz/memory/retirement_manager.hpp`
```cpp
enum class CompletionDomainType : std::uint8_t {
    Cpu = 0,
    GraphicsQueue = 1,
    ComputeQueue = 2,
    CopyQueue = 3,
};

struct CompletionDomainTag {};
using CompletionDomainId = core::StrongId<CompletionDomainTag, std::uint32_t>;

struct FenceDependency {
    CompletionDomainId domain{};
    std::uint64_t required_epoch{0};
};

struct RetireHandle {
    std::uint64_t slot{0};
    std::uint64_t generation{0};
    [[nodiscard]] constexpr bool is_valid() const noexcept { return generation != 0; }
    [[nodiscard]] constexpr auto operator<=>(const RetireHandle&) const noexcept = default;
};

class ITimelineProvider {
public:
    virtual ~ITimelineProvider() = default;
    [[nodiscard]] virtual core::Result<std::uint64_t> completed_epoch(
        CompletionDomainId domain) const noexcept = 0;
};

class SyntheticTimelineProvider final : public ITimelineProvider {
public:
    [[nodiscard]] CompletionDomainId register_domain(
        CompletionDomainType type,
        std::uint64_t initial_epoch = 0);
    [[nodiscard]] core::Status advance_domain(
        CompletionDomainId domain,
        std::uint64_t completed_epoch) noexcept;
    [[nodiscard]] core::Result<std::uint64_t> completed_epoch(
        CompletionDomainId domain) const noexcept override;
};

class RetirementManager {
public:
    explicit RetirementManager(std::shared_ptr<ITimelineProvider> timelines);
    ~RetirementManager() noexcept;

    [[nodiscard]] core::Result<RetireHandle> retire(
        std::uint64_t resource_key,
        std::span<const FenceDependency> dependencies,
        std::move_only_function<void()> reclaim_fn);

    [[nodiscard]] core::Status cancel(RetireHandle handle) noexcept;
    std::size_t poll() noexcept;

    [[nodiscard]] bool is_pending(RetireHandle handle) const noexcept;
    [[nodiscard]] std::size_t pending_count() const noexcept;
    [[nodiscard]] LockContentionSnapshot contention_stats() const noexcept;
};
```

### 5.8 `include/pz/memory/coherency_model.hpp`
```cpp
enum class ResourceOwnership : std::uint8_t {
    Unowned = 0,
    CpuExclusive = 1,
    GpuExclusive = 2,
    SharedExplicit = 3,
};

enum class VisibilityDomain : std::uint8_t {
    None     = 0,
    Cpu      = 1u << 0,
    Graphics = 1u << 1,
    Compute  = 1u << 2,
    Copy     = 1u << 3,
};

struct DirtyRange {
    std::uint64_t offset{0};
    std::uint64_t size{0};
    [[nodiscard]] constexpr auto operator<=>(const DirtyRange&) const noexcept = default;
};

enum class TransferDirection : std::uint8_t {
    CpuToGpu = 0,
    GpuToCpu = 1,
};

struct PendingTransfer {
    std::uint64_t transfer_id{0};
    TransferDirection direction{TransferDirection::CpuToGpu};
    std::uint64_t offset{0};
    std::uint64_t size{0};
    std::uint64_t source_version{0};
    FenceDependency completion_fence{};
};

struct CoherencyResourceState {
    PhysicalAllocationId backing_id{};
    core::ByteSize total_size{0};
    std::uint64_t cpu_version{1};
    std::uint64_t gpu_version{0};
    std::vector<DirtyRange> cpu_dirty_ranges{};
    std::vector<DirtyRange> gpu_dirty_ranges{};
    std::vector<PendingTransfer> pending_transfers{};
    platform::vm::PageAccess cpu_permissions{platform::vm::PageAccess::ReadWrite};
    bool gpu_writable{false};
    ResourceOwnership ownership{ResourceOwnership::CpuExclusive};
    std::uint8_t visibility_mask{static_cast<std::uint8_t>(VisibilityDomain::Cpu)};
    std::vector<FenceDependency> active_dependencies{};
};

struct HostWriteTrackingReport {
    bool private_write_watch_supported{false};
    bool section_view_write_watch_supported{false};
    std::uint32_t section_write_watch_os_error{0};
    bool veh_section_write_trap_verified{false};
};

[[nodiscard]] core::Result<HostWriteTrackingReport> probe_host_write_tracking_capabilities() noexcept;

class CoherencyTracker {
public:
    explicit CoherencyTracker(RetirementManager& retirement);

    [[nodiscard]] core::Status register_resource(
        PhysicalAllocationId backing_id,
        core::ByteSize size,
        platform::vm::PageAccess cpu_permissions = platform::vm::PageAccess::ReadWrite,
        bool gpu_writable = true);

    [[nodiscard]] core::Status unregister_resource(PhysicalAllocationId backing_id) noexcept;

    [[nodiscard]] core::Status transition_ownership(
        PhysicalAllocationId backing_id,
        ResourceOwnership new_ownership,
        platform::vm::PageAccess new_cpu_permissions,
        bool new_gpu_writable) noexcept;

    [[nodiscard]] core::Status record_cpu_write(
        PhysicalAllocationId backing_id,
        core::ByteSize offset,
        core::ByteSize size);

    [[nodiscard]] core::Result<std::uint64_t> schedule_cpu_to_gpu_upload(
        PhysicalAllocationId backing_id,
        core::ByteSize offset,
        core::ByteSize size,
        FenceDependency completion_fence);

    [[nodiscard]] core::Result<std::uint64_t> schedule_gpu_to_cpu_readback(
        PhysicalAllocationId backing_id,
        core::ByteSize offset,
        core::ByteSize size,
        FenceDependency completion_fence);

    [[nodiscard]] core::Status complete_transfer(
        PhysicalAllocationId backing_id,
        std::uint64_t transfer_id,
        VisibilityDomain target_visibility = VisibilityDomain::Graphics) noexcept;

    [[nodiscard]] core::Status validate_gpu_read(
        PhysicalAllocationId backing_id,
        core::ByteSize offset,
        core::ByteSize size,
        VisibilityDomain queue_domain) const noexcept;

    [[nodiscard]] core::Status record_gpu_write(
        PhysicalAllocationId backing_id,
        core::ByteSize offset,
        core::ByteSize size,
        VisibilityDomain queue_domain,
        FenceDependency write_fence);

    [[nodiscard]] core::Status validate_cpu_read(
        PhysicalAllocationId backing_id,
        core::ByteSize offset,
        core::ByteSize size) const noexcept;

    [[nodiscard]] core::Result<RetireHandle> retire_resource(
        PhysicalAllocationId backing_id,
        std::span<const FenceDependency> extra_dependencies,
        std::move_only_function<void()> reclaim_fn);

    [[nodiscard]] core::Result<CoherencyResourceState> snapshot(
        PhysicalAllocationId backing_id) const;
};
```
