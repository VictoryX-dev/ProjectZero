# Project Zero — Foundation Zero Architectural & Shared Interface Specification

> **Authority:** Lead Architect & Coordinator (architecture lead)
> **Status:** Binding contract for Milestone 1 (*Foundation Zero*). Contributors **must not** redefine shared public headers, CMake target names, namespace symbols, ownership rules, or directory boundaries without escalating to the architecture lead.

---

## 1. Host Toolchain & Sandbox Facts (`[VERIFIED]`)

- **OS / Workspace:** Windows x86-64, workspace root `<repo-root>`.
- **MSVC Environment Script:** `<VS2022-install-dir>/VC/Auxiliary/Build/vcvars64.bat`
- **CMake Binary:** `<VS2022-install-dir>/.../cmake.exe`
- **Ninja Binary:** `<VS2022-install-dir>/.../ninja.exe`
- **`clang-cl` Status on Host:** Not installed in VS2022 or `<LLVM-install-dir>` (`[VERIFIED]`). `CMakePresets.json` and `cmake/CompilerWarnings.cmake` **must** still define complete, valid `clang-cl` presets (`clang-debug`, `clang-release`, `clang-relwithdebinfo`) and `#if defined(__clang__)` / `#elif defined(_MSC_VER)` portability across all headers/sources, while build/verification reports must honestly record that `clang-cl.exe` is absent on this host rather than fabricating execution output.
- **Invocation Pattern in PowerShell (Sandboxed):**
  Run CMake/Ninja/CTest inside `cmd.exe /c` chaining `vcvars64.bat`:
  ```powershell
  cmd.exe /c "`"<VS2022-install-dir>/VC/Auxiliary/Build/vcvars64.bat`" >nul && `"<VS2022-install-dir>/.../cmake.exe`" --preset msvc-debug"
  ```
- **GoogleTest Dependency Rule:** `CMakeLists.txt` must check `if(EXISTS "${CMAKE_SOURCE_DIR}/third_party/googletest/CMakeLists.txt")` and use `add_subdirectory(third_party/googletest EXCLUDE_FROM_ALL)` (with `set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)`), falling back to `FetchContent` only if absent.

---

## 2. Strict File & Build Directory Ownership Matrix

Two workers must **never** edit the same file or run builds in the same binary directory.

| Member | Model | Owned Paths (Write Access) | Isolated Build Directories |
| :--- | :--- | :--- | :--- |

---

## 3. Core Architectural Decisions (Foundation Zero Baseline)

performance & architecture must expand and formalize these decisions (with context, rationale, rejected alternatives, invariants, and `[VERIFIED]` / `[INFERRED]` / `[UNKNOWN]` classifications) across `docs/architecture/*.md` and `docs/architecture/decisions.md`:

1. **ADR-001 — Explicit 11-Way Subsystem Boundary Architecture:**
   Strict separation between: (1) Native execution & ABI compatibility, (2) Guest virtual address management, (3) CPU-visible & GPU-visible memory domains, (4) Memory coherency & ownership state machine, (5) Resource lifetime & epoch/fence retirement, (6) Windows OS/kernel surface translation, (7) Graphics command processing (optional lightweight IR + direct D3D12 fast path), (8) Descriptor heap & publication management, (9) Queue submission & batching, (10) Synchronization & dependency DAG/timeline tracking, and (11) Structured diagnostics & profiling (QPC/ETW/PIX/Tracy hooks).
2. **ADR-002 — Decoupled Guest Memory Model (Console UMA vs. Discrete PC Hardware):**
   Xbox Series X (16 GB unified GDDR6) and Series S (10 GB unified GDDR6) operate on shared physical memory with coherent/semi-coherent CPU+GPU page tables (`[VERIFIED]` public hardware architecture). PC targets (reference: Ryzen 9 9950X3D + Radeon RX 9070 XT 16 GB VRAM + ~32 GB DDR5 RAM) separate host system RAM from PCIe/ReBAR device-local VRAM (`[VERIFIED]`). Guest VA reservations and guest physical aperture tables **must never** implicitly mirror host `D3D12_HEAP_TYPE` or rely on per-write `VirtualProtect` page-fault trapping. Memory regions carry explicit residency/ownership states (`CpuAuthoritative`, `GpuAuthoritative`, `SharedUploadOrReBar`, `ImmutableShared`) with explicit promotion/invalidation transitions rather than global locks or `VirtualProtect` storms.
3. **ADR-003 — Two-Tier Virtual Memory Architecture (Host Primitives vs. Guest VA Manager):**
   Foundation Zero implements `pz::platform::vm` — a deterministic, RAII-managed Windows host virtual memory primitive layer (`VirtualAlloc2` / `VirtualAlloc`, `VirtualFree`, `VirtualProtect`, `VirtualQuery`) enforcing Windows `64 KiB` allocation granularity vs. `4 KiB` page granularity invariants. Higher-level guest VA reservation trees, placeholder splitting, physical aliasing (`MapViewOfFile3`), and Series S/X memory budget profiles build *atop* `pz::platform::vm` in subsequent milestones.
4. **ADR-004 — Concurrency & Synchronization Discipline (No Speculative Lock-Free, No Global Mutexes):**
   Eliminate global runtime locks via shard/arena ownership, thread-local staging, and immutable published tables. Lock-free structures are prohibited unless justified by measured contention and accompanied by an explicit memory-ordering proof (`acquire`/`release` or formal state invariant). GPU/CPU resource retirement uses monotonic timeline fence values (`uint64_t` epochs), never premature destruction or reference-count races.
5. **ADR-005 — Dual-Path Graphics Command Architecture (Direct D3D12 + Optional Lightweight Command IR):**
   Support direct low-overhead translation onto D3D12 command lists where state maps 1:1, paired with an optional compact, linear, arena-allocated intermediate command representation (IR) for barrier coalescing, state validation, indirect/predicated lowering, future DXR BLAS/TLAS barrier synthesis, and deterministic replay/diagnostics.
6. **ADR-006 — Error Handling Without Exceptions in Runtime Boundaries (`std::expected`):**
   Use C++23 `std::expected<T, pz::core::Error>` across all fallible runtime boundaries. Zero silent error suppression; raw Win32 `GetLastError()` codes are preserved inside `Error::os_code`.
7. **ADR-007 — Honest Platform & Evidence Taxonomy (`[VERIFIED]`, `[INFERRED]`, `[UNKNOWN]`):**
   Every platform claim in documentation and capability probing in code must distinguish verified facts from inferences and unknowns (e.g., tri-state `CapabilityState::{Disabled, Enabled, Unknown}` when OS security/sandbox boundaries restrict VBS/HVCI queries).

---

## 4. CMake Target & Option Contract

`CMakeLists.txt` (minimum CMake `3.28`, project `ProjectZero LANGUAGES CXX`, C++23 standard required, extensions OFF):

- **Options:**
  - `PZ_BUILD_TESTS` (`ON` by default)
  - `PZ_BUILD_BENCHMARKS` (`ON` by default)
  - `PZ_WARNINGS_AS_ERRORS` (`ON` by default)
  - `PZ_ENABLE_ASAN` (`OFF` by default; enables `/fsanitize=address` when `ON`)
- **Targets:**
  1. `pz_core` (`STATIC`):
     - `PUBLIC` include dir: `${CMAKE_CURRENT_SOURCE_DIR}/include`
     - `PUBLIC` compile definitions: `NOMINMAX`, `WIN32_LEAN_AND_MEAN`, `_UNICODE`, `UNICODE`
     - Sources:
       - `src/core/cpu_features.cpp`
       - `src/core/platform_caps.cpp`
       - `src/core/time.cpp`
       - `src/core/config.cpp`
       - `src/core/log.cpp`
  2. `pz_platform_vm` (`STATIC`):
     - Links `PUBLIC pz_core`
     - Sources:
       - `src/platform/virtual_memory.cpp`
     - Note: Resolve `VirtualAlloc2` dynamically from `KernelBase.dll` (`GetModuleHandleW` + `GetProcAddress`) and `RtlGetVersion` dynamically from `ntdll.dll` to avoid SDK umbrella `.lib` conflicts while preserving full Windows 11 functionality.
  3. `pz_tests` (executable, built when `PZ_BUILD_TESTS` is `ON`):
     - Links `PRIVATE pz_core pz_platform_vm GTest::gtest_main`
     - Sources:
       - `tests/checked_math_tests.cpp`
       - `tests/core_runtime_tests.cpp`
       - `tests/virtual_memory_tests.cpp`
     - Discovered via `include(GoogleTest)` + `gtest_discover_tests(pz_tests)` with `enable_testing()`.
  4. `pz_benchmarks` (executable, built when `PZ_BUILD_BENCHMARKS` is `ON`):
     - Links `PRIVATE pz_core pz_platform_vm`
     - Sources:
       - `benchmarks/foundation_bench.cpp`

---

## 5. Exact Public C++23 Header & Symbol Contract

All public headers live under `include/pz/` and must compile cleanly under `/W4 /permissive- /Zc:__cplusplus /Zc:preprocessor /EHsc` (MSVC) and `-Wall -Wextra -Wpedantic` (`clang-cl`). memory subsystem may add helper overloads/methods provided every signature below exists with the exact semantics specified.

### 5.1 `include/pz/core/types.hpp` (`namespace pz::core`)
- Strong address & size types wrapping `std::uint64_t`:
  - `struct GuestVirtAddr`, `struct GuestPhysAddr`, `struct HostVirtAddr`, `struct ByteSize`
  - Each provides:
    - `constexpr explicit Type(std::uint64_t v = 0) noexcept`
    - `[[nodiscard]] constexpr std::uint64_t value() const noexcept`
    - `auto operator<=>(const Type&) const noexcept = default;`
  - `HostVirtAddr`:
    - `static HostVirtAddr from_ptr(const void* p) noexcept`
    - `[[nodiscard]] void* as_ptr() const noexcept`
    - `[[nodiscard]] std::byte* as_byte_ptr() const noexcept`
  - `ByteSize`:
    - `[[nodiscard]] static constexpr ByteSize kib(std::uint64_t n) noexcept { return ByteSize{n * 1024ULL}; }`
    - `[[nodiscard]] static constexpr ByteSize mib(std::uint64_t n) noexcept { return ByteSize{n * 1024ULL * 1024ULL}; }`
    - `[[nodiscard]] static constexpr ByteSize gib(std::uint64_t n) noexcept { return ByteSize{n * 1024ULL * 1024ULL * 1024ULL}; }`
    - `[[nodiscard]] constexpr bool is_zero() const noexcept { return value() == 0; }`
- Strong opaque identifier template:
  - `template <typename Tag, std::unsigned_integral Underlying = std::uint64_t> struct StrongId` with `invalid()` sentinel (`Underlying{0}`), `explicit constexpr StrongId(Underlying v = 0) noexcept`, `value()`, `is_valid()`, `<=>`.

### 5.2 `include/pz/core/error.hpp` (`namespace pz::core`)
```cpp
enum class ErrorCategory : std::uint8_t {
    None = 0,
    InvalidArgument,
    ArithmeticOverflow,
    AlignmentViolation,
    OutOfBounds,
    OutOfMemory,
    PlatformWin32,
    PermissionDenied,
    UnsupportedFeature,
    InvalidState,
    ConfigError,
};

[[nodiscard]] constexpr std::string_view to_string(ErrorCategory cat) noexcept;

struct Error {
    ErrorCategory category{ErrorCategory::None};
    std::uint32_t os_code{0};
    std::string_view message{};
    std::source_location location{std::source_location::current()};

    [[nodiscard]] static constexpr Error make(
        ErrorCategory cat,
        std::string_view msg,
        std::uint32_t os = 0,
        std::source_location loc = std::source_location::current()) noexcept;
};

template <typename T>
using Result = std::expected<T, Error>;

using Status = std::expected<void, Error>;
```

### 5.3 `include/pz/core/checked_math.hpp` (`namespace pz::core`)
- `template <std::unsigned_integral T> [[nodiscard]] constexpr Result<T> checked_add(T a, T b) noexcept;`
- `template <std::unsigned_integral T> [[nodiscard]] constexpr Result<T> checked_sub(T a, T b) noexcept;`
- `template <std::unsigned_integral T> [[nodiscard]] constexpr Result<T> checked_mul(T a, T b) noexcept;`
- `[[nodiscard]] constexpr bool is_power_of_two(std::uint64_t value) noexcept;` (`value != 0 && (value & (value - 1)) == 0`)
- `[[nodiscard]] constexpr bool is_aligned(std::uint64_t value, std::uint64_t alignment) noexcept;` (returns `false` if `!is_power_of_two(alignment)`)
- `[[nodiscard]] constexpr Result<std::uint64_t> align_up(std::uint64_t value, std::uint64_t alignment) noexcept;` (`AlignmentViolation` if `!is_power_of_two(alignment)`, `ArithmeticOverflow` if rounding wraps past `UINT64_MAX`)
- `[[nodiscard]] constexpr Result<std::uint64_t> align_down(std::uint64_t value, std::uint64_t alignment) noexcept;` (`AlignmentViolation` if `!is_power_of_two(alignment)`)
- `[[nodiscard]] constexpr Status validate_subrange(std::uint64_t container_size, std::uint64_t offset, std::uint64_t size) noexcept;` (overflow-safe validation that `offset + size <= container_size`)
- `[[nodiscard]] constexpr Result<HostVirtAddr> checked_advance(HostVirtAddr base, ByteSize delta) noexcept;`
- `[[nodiscard]] constexpr Result<GuestVirtAddr> checked_advance(GuestVirtAddr base, ByteSize delta) noexcept;`

### 5.4 `include/pz/core/scope.hpp` (`namespace pz::core`)
- `template <typename F> class ScopeExit` (`explicit ScopeExit(F&& fn) noexcept`, move-constructible, non-copyable, `void release() noexcept`, runs `fn()` in `~ScopeExit()` if active).
- `template <typename F> [[nodiscard]] constexpr ScopeExit<std::decay_t<F>> make_scope_exit(F&& fn) noexcept;`
- `template <typename Handle, typename Deleter, Handle InvalidValue = Handle{}> class UniqueResource` (move-only RAII wrapper with `.get()`, `.valid()`, `.release()`, `.reset()`).

### 5.5 `include/pz/core/cpu_features.hpp` (`namespace pz::core`)
```cpp
struct CpuFeatures {
    char vendor[13]{};
    char brand[49]{};
    std::uint32_t cache_line_bytes{64};
    bool sse4_1{false};
    bool sse4_2{false};
    bool popcnt{false};
    bool aes{false};
    bool pclmulqdq{false};
    bool avx{false};
    bool f16c{false};
    bool fma3{false};
    bool avx2{false};
    bool bmi1{false};
    bool bmi2{false};
    bool lzcnt{false};
    bool movbe{false};
    bool avx512f{false};
    bool avx512bw{false};
    bool avx512dq{false};
    bool avx512vl{false};
    bool sha{false};
    bool waitpkg{false};
    bool cx16{false};
    bool invariant_tsc{false};
    bool os_xsave_avx{false};
    bool os_xsave_avx512{false};

    [[nodiscard]] constexpr bool can_use_avx2() const noexcept { return avx2 && os_xsave_avx; }
    [[nodiscard]] constexpr bool can_use_avx512() const noexcept {
        return avx512f && avx512bw && avx512dq && avx512vl && os_xsave_avx512;
    }
};

[[nodiscard]] CpuFeatures query_cpu_features() noexcept;
[[nodiscard]] const CpuFeatures& cpu_features() noexcept;
```
*(Must verify `CPUID` OSXSAVE bit + `_xgetbv(0)` XMM/YMM/ZMM state enablement before setting `os_xsave_avx` / `os_xsave_avx512`.)*

### 5.6 `include/pz/core/platform_caps.hpp` (`namespace pz::core`)
```cpp
enum class CapabilityState : std::uint8_t {
    Disabled = 0,
    Enabled = 1,
    Unknown = 2,
};

struct PlatformCapabilities {
    std::uint64_t page_size{0};
    std::uint64_t allocation_granularity{0};
    std::uint64_t large_page_minimum{0};
    std::uint64_t total_physical_memory_bytes{0};
    HostVirtAddr min_application_address{0};
    HostVirtAddr max_application_address{0};
    std::uint32_t logical_processor_count{0};
    std::uint32_t physical_core_count{0};
    std::uint32_t numa_node_count{0};
    std::uint32_t windows_major{0};
    std::uint32_t windows_minor{0};
    std::uint32_t windows_build{0};
    bool virtual_alloc2_available{false};
    CapabilityState vbs_state{CapabilityState::Unknown};
};

[[nodiscard]] Result<PlatformCapabilities> query_platform_capabilities() noexcept;
[[nodiscard]] const PlatformCapabilities& platform_capabilities() noexcept;
```

### 5.7 `include/pz/core/time.hpp` (`namespace pz::core`)
```cpp
struct Duration {
    std::uint64_t nanoseconds{0};
    [[nodiscard]] constexpr double as_microseconds() const noexcept { return static_cast<double>(nanoseconds) / 1e3; }
    [[nodiscard]] constexpr double as_milliseconds() const noexcept { return static_cast<double>(nanoseconds) / 1e6; }
    [[nodiscard]] constexpr double as_seconds() const noexcept { return static_cast<double>(nanoseconds) / 1e9; }
    auto operator<=>(const Duration&) const noexcept = default;
};

struct Timestamp {
    std::uint64_t nanoseconds{0};
    auto operator<=>(const Timestamp&) const noexcept = default;
};

[[nodiscard]] constexpr Duration elapsed_between(Timestamp start, Timestamp end) noexcept;

class MonotonicClock {
public:
    [[nodiscard]] static Timestamp now() noexcept;
    [[nodiscard]] static std::uint64_t raw_ticks() noexcept;
    [[nodiscard]] static std::uint64_t frequency_hz() noexcept;
    [[nodiscard]] static Duration ticks_to_duration(std::uint64_t ticks) noexcept;
};
```
*(Must convert QPC ticks to nanoseconds using overflow-free quotient/remainder math: `(ticks / freq) * 1'000'000'000ULL + ((ticks % freq) * 1'000'000'000ULL) / freq`.)*

### 5.8 `include/pz/core/config.hpp` (`namespace pz::core`)
```cpp
enum class TargetConsoleProfile : std::uint8_t {
    SeriesX = 0,
    SeriesS = 1,
};

enum class LogLevel : std::uint8_t {
    Trace = 0,
    Debug = 1,
    Info = 2,
    Warn = 3,
    Error = 4,
    Fatal = 5,
    Off = 6,
};

class ConfigStore {
public:
    Status parse_text(std::string_view key_value_text);
    void set_string(std::string key, std::string value);
    void set_bool(std::string key, bool value);
    void set_u64(std::string key, std::uint64_t value);

    [[nodiscard]] Result<std::string_view> get_string(std::string_view key) const noexcept;
    [[nodiscard]] Result<bool> get_bool(std::string_view key) const noexcept;
    [[nodiscard]] Result<std::uint64_t> get_u64(std::string_view key) const noexcept;
    [[nodiscard]] bool contains(std::string_view key) const noexcept;
    void clear() noexcept;
};

struct RuntimeConfig {
    TargetConsoleProfile profile{TargetConsoleProfile::SeriesX};
    LogLevel min_log_level{LogLevel::Info};
    bool enable_diagnostics{true};
    bool enable_experimental_command_ir{false};

    [[nodiscard]] static Result<RuntimeConfig> from_store(const ConfigStore& store) noexcept;
};
```
*(`parse_text` parses `key = value` lines with `#` comments and whitespace trimming; rejects malformed lines or invalid bool/integer conversions with `ErrorCategory::ConfigError` rather than silently ignoring errors.)*

### 5.9 `include/pz/core/log.hpp` (`namespace pz::core`)
```cpp
struct LogRecord {
    Timestamp timestamp{};
    LogLevel level{LogLevel::Info};
    std::uint32_t thread_id{0};
    std::uint32_t error_code{0};
    std::string_view subsystem{};
    std::string_view message{};
    std::source_location location{};
};

class ILogSink {
public:
    virtual ~ILogSink() = default;
    virtual void write(const LogRecord& record) noexcept = 0;
    virtual void flush() noexcept {}
};

class MemoryRingLogSink final : public ILogSink {
public:
    explicit MemoryRingLogSink(std::size_t capacity = 256);
    void write(const LogRecord& record) noexcept override;
    [[nodiscard]] std::size_t total_written() const noexcept;
    [[nodiscard]] std::size_t size() const noexcept;
    void clear() noexcept;
};

class DiagnosticsSystem {
public:
    static Status initialize(LogLevel min_level = LogLevel::Info, std::shared_ptr<ILogSink> sink = nullptr) noexcept;
    static void shutdown() noexcept;
    [[nodiscard]] static bool is_initialized() noexcept;

    static void set_min_level(LogLevel level) noexcept;
    [[nodiscard]] static LogLevel min_level() noexcept;
    [[nodiscard]] static bool should_log(LogLevel level) noexcept;

    static void log(
        LogLevel level,
        std::string_view subsystem,
        std::string_view message,
        std::uint32_t error_code = 0,
        std::source_location loc = std::source_location::current()) noexcept;
};
```
*(`should_log` must read an `std::atomic<LogLevel>` with `memory_order_relaxed` on the fast path so suppressed log events take zero locks and zero heap allocations; `initialize()` and `shutdown()` must safely support repeated lifecycle cycles.)*

### 5.10 `include/pz/platform/virtual_memory.hpp` (`namespace pz::platform::vm`)
```cpp
enum class PageAccess : std::uint8_t {
    NoAccess = 0,
    ReadOnly,
    ReadWrite,
    ExecuteRead,
    ExecuteReadWrite,
};

struct ReserveOptions {
    core::HostVirtAddr preferred_base{0};
    core::HostVirtAddr min_address{0};
    core::HostVirtAddr max_address{0};
    std::uint64_t alignment{0};
    bool use_placeholder{false};
};

struct MemoryRegionInfo {
    core::HostVirtAddr base{0};
    core::HostVirtAddr allocation_base{0};
    core::ByteSize region_size{0};
    bool is_free{false};
    bool is_reserved{false};
    bool is_committed{false};
    PageAccess access{PageAccess::NoAccess};
};

[[nodiscard]] std::uint64_t system_page_size() noexcept;
[[nodiscard]] std::uint64_t system_allocation_granularity() noexcept;

class VirtualReservation {
public:
    VirtualReservation() noexcept = default;
    ~VirtualReservation() noexcept;

    VirtualReservation(VirtualReservation&& other) noexcept;
    VirtualReservation& operator=(VirtualReservation&& other) noexcept;

    VirtualReservation(const VirtualReservation&) = delete;
    VirtualReservation& operator=(const VirtualReservation&) = delete;

    [[nodiscard]] static core::Result<VirtualReservation> reserve(
        core::ByteSize size,
        const ReserveOptions& options = {}) noexcept;

    [[nodiscard]] core::Status commit(
        core::ByteSize offset,
        core::ByteSize size,
        PageAccess access = PageAccess::ReadWrite) noexcept;

    [[nodiscard]] core::Status decommit(
        core::ByteSize offset,
        core::ByteSize size) noexcept;

    [[nodiscard]] core::Result<PageAccess> protect(
        core::ByteSize offset,
        core::ByteSize size,
        PageAccess new_access) noexcept;

    [[nodiscard]] core::Result<MemoryRegionInfo> query(
        core::ByteSize offset = core::ByteSize{0}) const noexcept;

    core::Status release() noexcept;

    [[nodiscard]] core::HostVirtAddr base() const noexcept { return base_; }
    [[nodiscard]] core::ByteSize size() const noexcept { return size_; }
    [[nodiscard]] bool empty() const noexcept { return base_.value() == 0 || size_.is_zero(); }
    [[nodiscard]] std::span<std::byte> as_span() noexcept;
    [[nodiscard]] std::span<const std::byte> as_span() const noexcept;

private:
    core::HostVirtAddr base_{0};
    core::ByteSize size_{0};
};
```

#### Mandatory `VirtualReservation` Invariants:
1. `reserve`:
   - Rejects `size == 0` (`InvalidArgument`) and `!is_aligned(size.value(), system_page_size())` (`AlignmentViolation`).
   - If `options.use_placeholder` is true, requires `is_aligned(size.value(), system_allocation_granularity())` (or page/granularity requirement per Win32 `MEM_RESERVE_PLACEHOLDER`, rejecting invalid granularity cleanly).
   - If `options.alignment != 0`, validates `is_power_of_two(options.alignment)` and `options.alignment >= system_allocation_granularity()`.
   - If `options.preferred_base.value() != 0`, validates alignment to `max(system_allocation_granularity(), options.alignment)` (`AlignmentViolation` rather than letting Win32 round down silently!).
   - If `options.min_address` / `options.max_address` are non-zero, validates `min_address < max_address` and sufficient span; uses `VirtualAlloc2` with `MEM_ADDRESS_REQUIREMENTS` (or returns `UnsupportedFeature` if `VirtualAlloc2` is unavailable).
   - Never commits pages during `reserve` (`MEM_RESERVE` only).
2. `commit`, `decommit`, `protect`:
   - Reject empty reservation (`InvalidState`), `size == 0` (`InvalidArgument`), unaligned `offset` or `size` relative to `system_page_size()` (`AlignmentViolation`), and `validate_subrange(size_.value(), offset.value(), size.value())` failures (`OutOfBounds` / `ArithmeticOverflow`).
   - Preserve exact `GetLastError()` in `Error::os_code` on Win32 failures (`PlatformWin32` / `OutOfMemory` / `PermissionDenied`).
3. `release` / `~VirtualReservation`:
   - Calls `VirtualFree(base_.as_ptr(), 0, MEM_RELEASE)` and resets `base_ = 0`, `size_ = 0`. Calling `release()` on an already-empty reservation succeeds (`Status{}`) idempotently.
