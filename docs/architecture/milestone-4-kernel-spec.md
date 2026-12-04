# Project Zero — Milestone 4: Kernel Compatibility & Asynchronous I/O Specification

> **Authority:** Lead Architect & Coordinator (Architecture Lead)
> **Locked Baselines:**
> - `v0.1.0-foundation-zero` (`be44ce12e3f58f56bc10e4ea315afa8e4650ce94`)
> - `v0.2.0-memory-core` (`07e44e7f1dd66cbd638a484870195f780a84a84c`)
> - `v0.3.0-native-execution` (`172fddee56cd562e3d73b06d2f69b37eae23a078`)
> **Status:** Binding contract for Milestone 4 (`pz_kernel`). Contributors **must not** modify verified M1–M3 subsystems (`pz_core`, `pz_platform_vm`, `pz_memory`, `pz_exec`) unless a demonstrated correctness bug is approved by the architecture lead, and **must not** redefine shared headers, lock-ordering rules, or directory boundaries.

---

## 1. Baseline Preservation & Disjoint Ownership Matrix

- Keep `ADR-012` (CPU/GPU Coherency Gate) **explicitly OPEN**.
- Keep all M1–M3 headers, sources, benchmarks, and verification reports **untouched** (`0` diffs in `include/pz/{core,platform,memory,exec}/` and `src/{core,platform,memory,exec}/`).

| Worker | Model | Owned Paths (Write Access) | Isolated Build Directories |
| :--- | :--- | :--- | :--- |

---

## 2. Core Architectural Decisions & Global Lock Hierarchy (`ADR-018`–`ADR-022`)

1. **ADR-018 — Extended Global Lock Hierarchy & Non-Blocking Lock Discipline:**
   No lock may ever be held across a blocking OS wait (`WaitOnAddress`, `GetQueuedCompletionStatusEx`, `thread::join`) or across user/guest completion callbacks. Strict acquisition order from outer to inner:
   - **Level 0.5:** `KernelRuntime` lifecycle mutex (`ContentionMutex`).
   - **Level 0.7:** `GuestThreadManager` registry mutex (`ContentionMutex`). Never held during `join()`; acquires `ModuleExecutionLease` (Level 1.5 -> Level 2) before locking or outside blocking paths.
   - **Level 0.8:** `AsyncIoEngine` queue/slot shard mutexes (`ContentionMutex`). Pins guest buffers (`VaPinGuard`, Level 2) *before* acquiring slot locks; invokes completion callbacks strictly **outside** all internal locks.
   - **Level 0.9:** `GuestHandleTable` shard `ContentionSharedMutex` (`32` cache-line-aligned `alignas(64)` shards). Pure short metadata leaf: increments `KernelObject`'s atomic intrusive ref-count under shard lock and drops object refs **after** releasing shard lock.
   - **Level 0.95:** `WaitableObject` state `ContentionMutex` (`alignas(64)`). Multi-object operations (`wait_any`, `wait_all`) lock target objects in **strictly ascending immutable `object_id` order** (`obj_a->object_id() < obj_b->object_id()`), eliminating multi-wait deadlocks.
   - **Levels 1.0 – 6.0:** Existing M1–M3 hierarchy (`CoherencyTracker` -> `ModuleLoader` -> `GuestVaManager` -> `PhysicalMemoryManager` -> `PersistentBackingArena` -> `RetirementManager` -> `UnwindRegistry` -> Level 6 leaf atomics).

2. **ADR-019 — Sharded Non-Wrapping Handle Table & Atomic Two-Phase `wait_all`:**
   - **Opaque 64-bit `GuestHandle`:** Packs `[shard: 5 bits | slot: 19 bits | generation: 40 bits]`. Raw Win32 `HANDLE`s are never exposed as guest handles. When a slot reaches `max_generations_per_slot` (default `0xFFFF'FFFFFFULL`, configurable in tests to verify exhaustion), the slot is **permanently retired** and never reused, guaranteeing stale handles can **never** become valid via generation wraparound.
   - **Atomic Non-Destructive `wait_all`:** Rejects duplicate `object_id`s in multi-object waits (`InvalidArgument`). Under ascending-`object_id` locks on all $N$ objects, first verifies `can_satisfy_unlocked(waiter_tid)` on **all $N$** without mutating state; mutates (`commit_satisfy_unlocked`) **if and only if all $N$ succeed simultaneously**. Waiters sleep outside locks on a `WaitOnAddress` state word (`KernelBase.dll` dynamic resolution) and never lose auto-reset event signals when a woken `wait_all` cannot yet satisfy its remaining objects.

3. **ADR-020 — 1:1 Native Guest Threading, Non-Cooperative Shutdown Policy & PE Static TLS Blocker:**
   - Each `GuestThread` executes on a dedicated 1:1 native OS thread (zero cross-thread migration, preserving Win32 thread ID, FLS `ExecutionContext`, `GuestTlsManager`, and mutex ownership).
   - The host thread wrapper holds `pz::exec::ModuleExecutionLease` (`+ VaPinGuard`) until **after** `ExecutionEngine::invoke_seh_guarded` returns to host C++ code, abandons any still-held `KernelMutex`es on thread exit (`WaitStatus::Abandoned`), and signals the `GuestThread` `WaitableObject`.
   - **Non-Cooperative Thread Policy:** Never call `TerminateThread`. If `shutdown(timeout)` expires with a stranded non-cooperative guest thread still running, `KernelRuntime` transitions to `ShutdownStrandedThreads` (`InvalidState`), **intentionally retains that thread's `ModuleExecutionLease` and `VaPinGuard` for the remainder of process lifetime** (leak-over-UAF safety!), and relies on process termination (e.g. disposable child-process exit) for OS reclamation.
   - **Section 7 PE Static TLS Follow-Up:** MSVC x64 `__declspec(thread)` compiles to direct reads of `gs:[58h]` (`TEB->ThreadLocalStoragePointer[_tls_index]`), an array privately owned by `ntdll.dll` with no documented Win32 allocation API for manually mapped modules (`[VERIFIED]` via original synthetic `__declspec(thread)` payload). Modifying `gs:[58h]` is prohibited; therefore deterministic rejection of static `.tls` / TLS callbacks in `ModuleLoader` is retained and documented.

4. **ADR-021 — Per-Handle High-Resolution Timers & Contiguous-Watermark Out-of-Order CPU Timelines:**
   - Timers use `MonotonicClock` deadlines + Win32 `CreateWaitableTimerExW(..., CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, ...)` (per-handle high precision, **zero** global `timeBeginPeriod` side effects).
   - `CpuCompletionTimeline` issues sequential `CpuWorkTicket`s (`1, 2, 3, ...`) and tracks both a `contiguous_completed_watermark` ($W$) and an `out_of_order_completed` set ($> W$). Completing ticket `3` before ticket `2` records `3` in `out_of_order_completed` while keeping $W = 1$, advancing the `Cpu` domain in `MultiDomainTimelineHost` (`ITimelineProvider` for `RetirementManager`) **only** when contiguous tickets `1..W` have all completed, and **never** advancing `GraphicsQueue`, `ComputeQueue`, or `CopyQueue` domains!

5. **ADR-022 — Sandboxed Overlapped + IOCP Storage Backend & 5-State Request Ownership Gate:**
   - `SandboxedFileSystem` enforces read-only containment inside a canonical root directory verified **post-open on the Win32 `HANDLE`** via `BY_HANDLE_FILE_INFORMATION` (rejecting directories and `FILE_ATTRIBUTE_REPARSE_POINT` symlinks/junctions) and `GetFinalPathNameByHandleW` prefix matching.
   - Selects explicit Win32 Overlapped `ReadFile` + `CreateIoCompletionPort` (`GetQueuedCompletionStatusEx` batch harvest) behind replaceable `IAsyncIoBackend` (documenting future `DirectStorage` queue/batch/decompression/GPU-upload integration seams without premature performance claims).
   - **Mandatory 5-State `IoRequestSlot` Lifecycle:** `Free -> Submitted -> PendingOs -> CancelRequested -> TerminalCompleted -> Reclaimed/Free`.
     - Acquires `KernelObjectRef<SandboxedFile>`, `memory::VaPinGuard` on destination guest buffer, and optional `ModuleExecutionLease` **before** calling `ReadFile`.
     - Exact Win32 IOCP rule: when `ReadFile` returns `TRUE` (synchronous cache hit) OR `FALSE` with `ERROR_IO_PENDING`, an IOCP completion packet **will** arrive — slot stays in `PendingOs` until `GetQueuedCompletionStatusEx` reaps that packet! Only when `ReadFile` returns `FALSE` with `err != ERROR_IO_PENDING` (e.g., immediate `ERROR_HANDLE_EOF`) is no IOCP packet queued, transitioning directly to terminal completion.
     - `cancel(IoRequestId)` transitions `PendingOs -> CancelRequested` and calls `CancelIoEx(file_handle, &slot.overlapped)` — **never** freeing `OVERLAPPED` or unpinning guest memory until the kernel IOCP delivers the terminal packet! Callbacks execute strictly outside internal locks.

---

## 3. CMake & Target Contract (build & test)

Keep all M1–M3 targets unchanged. Add to `CMakeLists.txt`:

1. **`pz_kernel`** (`STATIC`, links `PUBLIC pz_core pz_platform_vm pz_memory pz_exec`):
   - `src/kernel/kernel_object.cpp`
   - `src/kernel/handle_table.cpp`
   - `src/kernel/sync_primitives.cpp`
   - `src/kernel/guest_thread.cpp`
   - `src/kernel/timer_and_timeline.cpp`
   - `src/kernel/filesystem.cpp`
   - `src/kernel/async_io.cpp`
   - `src/kernel/kernel_runtime.cpp`
2. **Synthetic Payloads (`tests/exec/payloads/CMakeLists.txt`):**
   - `payload_tls_static_rejected` (original C source using `__declspec(thread)` + minimal `_tls_used` layout so `link.exe` emits a genuine PE32+ `.tls` directory — never executed, used to verify `PeParser` `has_static_tls` + `ModuleLoader` rejection!).
   - `payload_m4_integrated` (original freestanding C guest module importing synthetic kernel service thunks from `pz_guest_imports`: worker entrypoint, shared buffer processing, kernel event/mutex/semaphore synchronization, async file read submission/wait, FNV-1a/CRC64 deterministic block checksum verification!).
3. **`pz_kernel_tests`** (executable linking `pz_kernel`, `GTest::gtest_main`, discovered via `gtest_discover_tests(pz_kernel_tests)`, supporting `--pz-child-case=<name>` disposable child-process isolation with timeouts):
   - `tests/kernel/handle_and_sync_tests.cpp`
   - `tests/kernel/thread_tls_timeline_tests.cpp`
   - `tests/kernel/async_io_and_fs_tests.cpp`
   - `tests/kernel/integrated_workload_and_fuzz_tests.cpp`
4. **`pz_kernel_benchmarks`** (executable linking `pz_kernel`):
   - `benchmarks/kernel_compat_bench.cpp`

---

## 4. Exact Public C++23 Header Contracts (`namespace pz::kernel`)

### 4.1 `include/pz/kernel/kernel_object.hpp` (memory subsystem)
```cpp
enum class KernelObjectType : std::uint8_t {
    Invalid = 0,
    Event = 1,
    Mutex = 2,
    Semaphore = 3,
    Thread = 4,
    Timer = 5,
    File = 6,
};

enum AccessRights : std::uint32_t {
    kAccessNone        = 0,
    kAccessQuery       = 1u << 0,
    kAccessSynchronize = 1u << 1,
    kAccessModifyState = 1u << 2,
    kAccessRead        = 1u << 3,
    kAccessWrite       = 1u << 4,
    kAccessAll         = 0x1Fu,
};

enum class WaitStatus : std::uint8_t {
    Signaled = 0,
    Abandoned = 1,
    Timeout = 2,
    Cancelled = 3,
};

struct WaitResult {
    WaitStatus status{WaitStatus::Signaled};
    std::uint32_t satisfied_index{0}; // For wait_any (0 for wait_single / wait_all)
    bool any_abandoned{false};
};

class KernelObject {
public:
    explicit KernelObject(KernelObjectType type) noexcept;
    virtual ~KernelObject() = default;

    KernelObject(const KernelObject&) = delete;
    KernelObject& operator=(const KernelObject&) = delete;

    [[nodiscard]] KernelObjectType object_type() const noexcept { return type_; }
    [[nodiscard]] std::uint64_t object_id() const noexcept { return object_id_; }

    void retain() const noexcept;
    void release() const noexcept;
    [[nodiscard]] std::uint64_t ref_count() const noexcept;

    virtual void on_all_handles_closed() noexcept {}

private:
    KernelObjectType type_{KernelObjectType::Invalid};
    std::uint64_t object_id_{0};
    mutable std::atomic<std::uint64_t> ref_count_{1};
};

template <typename T>
class KernelObjectRef {
    // Move/copy smart intrusive pointer calling retain() / release()
};

struct WaitRegistration;

class WaitableObject : public KernelObject {
public:
    explicit WaitableObject(KernelObjectType type) noexcept;
    ~WaitableObject() override = default;

    [[nodiscard]] memory::ContentionMutex& state_mutex() const noexcept { return state_mutex_; }

    // Called ONLY while holding state_mutex_!
    [[nodiscard]] virtual bool can_satisfy_unlocked(std::uint64_t waiter_thread_id) const noexcept = 0;
    // Returns true if acquisition was abandoned (for Mutex), false for normal Signaled.
    [[nodiscard]] virtual bool commit_satisfy_unlocked(std::uint64_t waiter_thread_id) noexcept = 0;

    void attach_waiter_unlocked(WaitRegistration* reg);
    void detach_waiter_unlocked(WaitRegistration* reg) noexcept;

protected:
    void notify_waiters_unlocked(bool wake_all) noexcept;
    mutable memory::ContentionMutex state_mutex_{};
    std::vector<WaitRegistration*> waiters_{};
};
```

### 4.2 `include/pz/kernel/handle_table.hpp` (memory subsystem)
```cpp
struct GuestHandleTag {};
using GuestHandle = core::StrongId<GuestHandleTag, std::uint64_t>;

struct HandleTableConfig {
    std::uint32_t max_handles{65536};
    std::uint64_t max_generations_per_slot{0xFFFF'FFFF'FFULL}; // 40-bit max; configurable in tests
};

struct HandleEntryInfo {
    KernelObjectType type{KernelObjectType::Invalid};
    std::uint32_t granted_access{0};
    std::uint64_t object_id{0};
    std::uint64_t object_ref_count{0};
};

class GuestHandleTable {
public:
    explicit GuestHandleTable(const HandleTableConfig& config = {});
    ~GuestHandleTable() noexcept;

    [[nodiscard]] core::Result<GuestHandle> insert(
        KernelObjectRef<KernelObject> object,
        std::uint32_t granted_access = kAccessAll) noexcept;

    [[nodiscard]] core::Result<GuestHandle> duplicate(
        GuestHandle source_handle,
        std::uint32_t desired_access = 0,
        bool inherit_same_access = true) noexcept;

    [[nodiscard]] core::Result<KernelObjectRef<KernelObject>> resolve(
        GuestHandle handle,
        KernelObjectType expected_type, // Invalid = any type
        std::uint32_t required_access) const noexcept;

    template <typename T>
    [[nodiscard]] core::Result<KernelObjectRef<T>> resolve_as(
        GuestHandle handle,
        KernelObjectType expected_type,
        std::uint32_t required_access) const noexcept;

    [[nodiscard]] core::Status close(GuestHandle handle) noexcept;
    void close_all() noexcept;

    [[nodiscard]] core::Result<HandleEntryInfo> query(GuestHandle handle) const noexcept;
    [[nodiscard]] std::size_t active_handle_count() const noexcept;
    [[nodiscard]] std::size_t permanently_retired_slot_count() const noexcept;
    [[nodiscard]] memory::LockContentionSnapshot contention_stats() const noexcept;
};
```

### 4.3 `include/pz/kernel/sync_primitives.hpp` (memory subsystem)
- **`CancellationToken` / `CancellationSource`:** Atomic cancellation flag + subscriber callback list (invoked outside lock on `request_cancel()`) so blocked `WaitService` waits and `AddressWaitService` calls wake deterministically when cancelled!
- **`KernelEvent final : public WaitableObject`:** `EventType::{ManualReset, AutoReset}`, `set()`, `reset()`, `is_signaled()`. Auto-reset `set()` preserves `signaled_ = true` until a waiter actually executes `commit_satisfy_unlocked()`, re-notifying remaining waiters if a woken `wait_all` cannot commit all its targets!
- **`KernelMutex final : public WaitableObject`:** Recursive by `waiter_thread_id` (guest thread ID or fallback host thread key), `release_mutex(std::uint64_t caller_thread_id) -> core::Status`, `abandon_by_owner(std::uint64_t dead_thread_id) noexcept`, `recursion_count()`, `is_abandoned()`.
- **`KernelSemaphore final : public WaitableObject`:** `initial_count`, `max_count`, `release_semaphore(std::uint32_t count) -> core::Result<std::uint32_t>` (returns previous count; fails with `OutOfBounds` if `current + count > max_count`).
- **`WaitService`:**
  - `static wait_single(WaitableObject& obj, std::uint64_t waiter_tid, std::optional<core::Duration> timeout = std::nullopt, const CancellationToken* cancel = nullptr) noexcept -> core::Result<WaitResult>`
  - `static wait_multiple(std::span<WaitableObject* const> objects, bool wait_all, std::uint64_t waiter_tid, std::optional<core::Duration> timeout = std::nullopt, const CancellationToken* cancel = nullptr) noexcept -> core::Result<WaitResult>`
  - Handle-level helpers resolving `GuestHandle`s with `kAccessSynchronize` into local `KernelObjectRef<WaitableObject>`s **held throughout the entire pending wait**!
- **`AddressWaitService`:**
  - `wait_on_guest_address(memory::GuestVaManager& va_mgr, memory::VaHandle alloc_handle, core::GuestVirtAddr guest_addr, const void* compare_value, std::size_t value_size, std::optional<core::Duration> timeout = std::nullopt, const CancellationToken* cancel = nullptr) noexcept -> core::Result<WaitStatus>` (pins `alloc_handle` via `VaPinGuard`, validates `value_size` $\in \{1, 2, 4, 8\}$ and natural alignment, uses dynamically resolved Win32 `WaitOnAddress`!).
  - `wake_guest_address_single(memory::GuestVaManager& va_mgr, core::GuestVirtAddr guest_addr) noexcept -> core::Status`
  - `wake_guest_address_all(memory::GuestVaManager& va_mgr, core::GuestVirtAddr guest_addr) noexcept -> core::Status`

### 4.4 `include/pz/kernel/guest_thread.hpp` (memory subsystem)
```cpp
struct GuestThreadTag {};
using GuestThreadId = core::StrongId<GuestThreadTag, std::uint64_t>;

enum class GuestThreadState : std::uint8_t {
    Created = 0,
    Running = 1,
    Completed = 2,
    Faulted = 3,
    StrandedOnShutdown = 4,
};

struct GuestThreadDesc {
    exec::ModuleHandle module{};
    core::GuestVirtAddr entry_point{0};
    std::uint64_t arg0{0};
    std::uint64_t arg1{0};
    std::string debug_name{};
};

struct GuestThreadInfo {
    GuestThreadId thread_id{};
    GuestThreadState state{GuestThreadState::Created};
    std::uint64_t exit_code{0};
    std::uint32_t seh_exception_code{0};
    bool cancel_requested{false};
};

class GuestThread final : public WaitableObject {
public:
    // Signaled (manual-reset semantics) once thread reaches Completed or Faulted!
    [[nodiscard]] GuestThreadId thread_id() const noexcept;
    [[nodiscard]] GuestThreadInfo info() const noexcept;
    void request_cancel() noexcept;
    [[nodiscard]] const CancellationToken& cancellation_token() const noexcept;
    void register_held_mutex(KernelObjectRef<KernelMutex> mtx);
    void unregister_held_mutex(const KernelMutex* mtx) noexcept;
};

class GuestThreadManager {
public:
    GuestThreadManager(
        exec::ModuleLoader& loader,
        exec::ExecutionEngine& engine,
        GuestHandleTable& handles) noexcept;
    ~GuestThreadManager() noexcept;

    [[nodiscard]] core::Result<std::pair<GuestHandle, GuestThreadId>> create_thread(
        const GuestThreadDesc& desc) noexcept;

    [[nodiscard]] static GuestThreadId current_guest_thread_id() noexcept; // or host-derived unique ID
    [[nodiscard]] static GuestThread* current_guest_thread() noexcept;

    [[nodiscard]] core::Result<WaitResult> join_thread(
        GuestHandle thread_handle,
        std::optional<core::Duration> timeout = std::nullopt) noexcept;

    // Requests cancellation on all active threads and waits up to timeout; never calls TerminateThread!
    [[nodiscard]] core::Status shutdown_and_drain(core::Duration timeout) noexcept;
    [[nodiscard]] std::size_t active_thread_count() const noexcept;
    [[nodiscard]] std::size_t stranded_thread_count() const noexcept;
};
```

### 4.5 `include/pz/kernel/timer_and_timeline.hpp` (performance & architecture)
- `struct Deadline { core::Timestamp target{}; static Deadline after(core::Duration rel) noexcept; static Deadline at(core::Timestamp abs) noexcept; [[nodiscard]] core::Duration remaining() const noexcept; [[nodiscard]] bool expired() const noexcept; };`
- `[[nodiscard]] bool high_resolution_waitable_timer_supported() noexcept;`
- `class KernelTimer final : public WaitableObject` (`ManualReset` or `AutoReset` one-shot / periodic deadline timer driven by high-res Win32 waitable timer worker or `WaitableTimer` reaper, supporting `set_relative(Duration)`, `set_absolute(Timestamp)`, `cancel()`).
- `class MultiDomainTimelineHost final : public memory::ITimelineProvider` + `class CpuCompletionTimeline`:
  - `allocate_work_ticket() noexcept -> std::uint64_t`
  - `complete_work_ticket(std::uint64_t ticket) -> core::Status` (updates `out_of_order_completed_` and sweeps `contiguous_completed_watermark_` forward into `MultiDomainTimelineHost`'s `Cpu` domain without touching `GraphicsQueue`/`ComputeQueue`/`CopyQueue` domains!)
  - `contiguous_completed_epoch() const noexcept -> std::uint64_t`
  - `is_ticket_complete(std::uint64_t ticket) const noexcept -> bool`

### 4.6 `include/pz/kernel/filesystem.hpp` (performance & architecture)
```cpp
struct FileOpenOptions {
    bool unbuffered{false}; // FILE_FLAG_NO_BUFFERING for storage benchmark isolation
};

class SandboxedFile final : public KernelObject {
public:
    ~SandboxedFile() override;
    [[nodiscard]] std::uint64_t file_size() const noexcept { return file_size_; }
    [[nodiscard]] bool is_unbuffered() const noexcept { return unbuffered_; }
    [[nodiscard]] std::uint64_t sector_alignment() const noexcept { return sector_alignment_; }
    [[nodiscard]] void* native_handle() const noexcept { return handle_; } // Internal to pz_kernel I/O backend!
};

class SandboxedFileSystem {
public:
    [[nodiscard]] static core::Result<std::unique_ptr<SandboxedFileSystem>> create(
        const std::filesystem::path& root_directory) noexcept;

    [[nodiscard]] core::Result<KernelObjectRef<SandboxedFile>> open_file_read_only(
        std::string_view relative_utf8_path,
        const FileOpenOptions& options = {}) const noexcept;

    [[nodiscard]] const std::filesystem::path& canonical_root() const noexcept;
};
```

### 4.7 `include/pz/kernel/async_io.hpp` (performance & architecture)
```cpp
struct IoRequestTag {};
using IoRequestId = core::StrongId<IoRequestTag, std::uint64_t>;

enum class IoPriority : std::uint8_t {
    Low = 0,
    Normal = 1,
    High = 2,
};

enum class IoRequestState : std::uint8_t {
    Free = 0,
    Submitted = 1,
    PendingOs = 2,
    CancelRequested = 3,
    TerminalCompleted = 4,
    Reclaimed = 5,
};

struct IoCompletionResult {
    IoRequestId request_id{};
    core::Status status{};
    std::uint64_t bytes_transferred{0};
    bool was_cancelled{false};
    bool hit_eof{false};
};

struct AsyncReadRequest {
    GuestHandle file_handle{};
    memory::VaHandle dest_va_handle{};
    core::GuestVirtAddr dest_guest_addr{0};
    core::ByteSize byte_count{0};
    std::uint64_t file_offset{0};
    IoPriority priority{IoPriority::Normal};
    GuestHandle completion_event{}; // Optional KernelEvent signaled on terminal completion
    exec::ModuleHandle callback_module{}; // Optional module pinned while callback pending/running
    std::move_only_function<void(const IoCompletionResult&)> completion_callback{};
};

struct AsyncIoConfig {
    std::uint32_t max_in_flight_requests{1024};
    std::uint32_t iocp_worker_threads{2};
};

struct AsyncIoMetrics {
    std::uint64_t total_submitted{0};
    std::uint64_t total_completed{0};
    std::uint64_t total_cancelled{0};
    std::uint64_t current_in_flight{0};
    std::uint64_t peak_in_flight{0};
    std::uint64_t os_read_file_calls{0};
    std::uint64_t os_gqcs_calls{0};
    std::uint64_t os_cancel_calls{0};
    memory::LockContentionSnapshot contention{};
};

class IAsyncIoBackend {
public:
    virtual ~IAsyncIoBackend() = default;
    // Backend-replaceable contract (Win32 IOCP initial backend; future DirectStorage seam)
};

class AsyncIoEngine {
public:
    [[nodiscard]] static core::Result<std::unique_ptr<AsyncIoEngine>> create(
        const AsyncIoConfig& config,
        GuestHandleTable& handles,
        memory::GuestVaManager& va_mgr,
        exec::ModuleLoader* module_loader = nullptr) noexcept;

    ~AsyncIoEngine() noexcept;

    [[nodiscard]] core::Result<IoRequestId> submit_read(AsyncReadRequest request) noexcept;
    [[nodiscard]] core::Status submit_read_batch(
        std::span<AsyncReadRequest> requests,
        std::span<core::Result<IoRequestId>> out_ids) noexcept;

    [[nodiscard]] core::Status cancel_request(IoRequestId request_id) noexcept;
    [[nodiscard]] core::Result<IoCompletionResult> query_completion(IoRequestId request_id) const noexcept;
    [[nodiscard]] core::Status acknowledge_and_reclaim(IoRequestId request_id) noexcept;
    // Note: if auto_reclaim or polling model is used, ensure IoRequestSlot NEVER reuses IoRequestId or
    // frees OVERLAPPED/VaPinGuard before OS IOCP terminal delivery AND callback completion!

    [[nodiscard]] core::Status drain_all(core::Duration timeout) noexcept;
    [[nodiscard]] core::Status shutdown(core::Duration timeout) noexcept;
    [[nodiscard]] AsyncIoMetrics metrics() const noexcept;
};
```
*(Important lifecycle clarity on `IoRequestSlot` reclamation: while `Submitted`, `PendingOs`, or `CancelRequested`, the slot holds `OVERLAPPED`, `VaPinGuard`, `KernelObjectRef<SandboxedFile>`, and optional `ModuleExecutionLease`. When the IOCP reaper harvests the OS terminal completion packet, it transitions to `TerminalCompleted`, releases `VaPinGuard` + file ref, invokes `completion_callback` and signals `completion_event` **strictly outside locks**, caches the `IoCompletionResult` in a bounded history/result ring or holds the slot until `acknowledge_and_reclaim` — or if `acknowledge_and_reclaim` is optional, auto-reclaims slots that have a callback/event or upon `acknowledge_and_reclaim`! Better yet: keep the slot in `TerminalCompleted` until `acknowledge_and_reclaim(id)` is called — OR add `bool auto_reclaim{false}` on `AsyncReadRequest` defaulting to `false` so callers can inspect `query_completion(id)` and call `acknowledge_and_reclaim(id)` deterministically, testing double-reclaim rejection (`InvalidState`), while `auto_reclaim = true` auto-transitions `TerminalCompleted -> Reclaimed -> Free` right after callback/event delivery for high-throughput fire-and-forget benchmarks, and `shutdown()` reclaims any unacknowledged terminal slots cleanly! **BOTH ergonomic testing of all 5 states AND zero-leak high-throughput benchmarking in one clean design!**)*

### 4.8 `include/pz/kernel/kernel_runtime.hpp` (performance & architecture)
- Unified `KernelRuntime` owning `GuestHandleTable`, `GuestThreadManager`, `MultiDomainTimelineHost`, `CpuCompletionTimeline`, `memory::RetirementManager`, `SandboxedFileSystem`, and `AsyncIoEngine`, with deterministic multi-phase `shutdown(core::Duration timeout)`:
  1. Reject new thread/I/O submissions (`shutting_down_ = true`).
  2. Request cooperative cancellation on all `GuestThread`s & drain guest threads (`GuestThreadManager::shutdown_and_drain`).
  3. Cancel & drain all in-flight async I/O (`AsyncIoEngine::shutdown`).
  4. Poll `RetirementManager` and close remaining handles (`GuestHandleTable::close_all`), returning `Status` (or `InvalidState` if a non-cooperative guest thread had to be stranded safely per `ADR-020`).
  Supports repeated create -> run -> shutdown cycles cleanly!
