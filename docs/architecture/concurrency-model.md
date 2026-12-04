# Project Zero — Concurrency & Synchronization Architecture

> **Authority:** Formalizes `ADR-004`, `ADR-010`, `ADR-017`, `ADR-018`–`ADR-022`, `ADR-023`, and `ADR-027`–`ADR-031` from [foundation-zero-spec.md](foundation-zero-spec.md), [milestone-2-memory-core-spec.md](milestone-2-memory-core-spec.md), [milestone-3-native-execution-spec.md](milestone-3-native-execution-spec.md), [milestone-4-kernel-spec.md](milestone-4-kernel-spec.md), [milestone-5-graphics-spec.md](milestone-5-graphics-spec.md), and [milestone-6-graphics-execution-spec.md](milestone-6-graphics-execution-spec.md).
> **Goal:** Achieve predictable, deadlock-free multi-core scaling across modern x86-64 CPUs (1–32+ hardware threads) with deterministic frame pacing and zero data races.

---

## 1. Core Concurrency Invariants

1. **No Global Runtime Mutexes:** No hot-path subsystem (memory lookup, arena allocation, descriptor staging, command recording, diagnostics, or resource tracking) may serialize unrelated threads behind a single global lock.
2. **No Speculative Lock-Free Code:** Lock-free data structures (`std::atomic` CAS loops, lock-free queues, hazard pointers) are **prohibited by default**. They may be introduced *only* when:
   - Microbenchmarks demonstrate measurable lock contention on the target path, **and**
   - The implementation includes a written memory-ordering proof (`acquire`/`release`, `seq_cst`, or ABA-safety invariant) reviewed independently by independent verification.
3. **Explicit Ownership Over Shared Mutable State:** Prefer single-writer / thread-local ownership, sharded arenas, and immutable published snapshots over fine-grained mutable sharing.
4. **Strict Lock Hierarchy & Contention Instrumentation (`ADR-010`):** Every runtime mutex is wrapped in cache-line-aligned (`alignas(64)`) `ContentionMutex` or `ContentionSharedMutex` measuring `acquisitions` and `contentions` (`try_lock` / `try_lock_shared` miss prior to blocking).
5. **Multi-Domain Epoch Retirement:** Resource destruction is governed exclusively by monotonically advancing `uint64_t` timeline epochs across independent execution domains (`Cpu`, `GraphicsQueue`, `ComputeQueue`, `CopyQueue`), with reclamation callbacks invoked strictly outside internal locks.

---

## 2. Strict Global Lock Hierarchy (`ADR-010`, Extended in `ADR-017`, `ADR-018` & `ADR-023`)

No lock may **ever** be held across a blocking OS wait (`WaitOnAddress`, `GetQueuedCompletionStatusEx`, `WaitForSingleObject` on GPU fence events, `std::thread::join`) or across user/guest completion callbacks (`ADR-018`, `ADR-023`). To make deadlock structurally impossible across Graphics, Kernel, Native Execution, Memory Core, and all subsequent subsystems, locks **must** be acquired strictly in outer-to-inner ascending level order (and ascending shard/partition/queue/`object_id` order within any level):

| Level | Owner | Lock Type | Ordering & Scope Rules |
| :---: | :--- | :--- | :--- |
| **Level 0.3 (Outer)** | `GraphicsRuntime`, `D3d12DeviceContext`, `SwapchainPresenter` | `ContentionMutex` | Device/swapchain lifecycle, resize, and DRED/device-loss diagnostic state. Released before blocking `wait_for_gpu_idle()`, DXGI `Present()`, or frame-latency waitable object waits (`ADR-030`). |
| **Level 0.35** | `AssetStreamer` | `ContentionMutex` | 10-state asset lifecycle table, bounded staging budget, and priority queues (`Low/Normal/High`). Never held across `AsyncIoEngine` waits, `Copy` queue submits, or GPU fence waits (`ADR-029`). |
| **Level 0.4** | `GpuCoherencyManager` | 32× Shard `ContentionMutex` | Strictly ascending `GpuResourceId` shard order. Serializes dirty-page harvest / shadow diff / snapshot copy per resource. |
| **Level 0.45** | `PipelineCache`, `IndirectExecutionManager` | `ContentionSharedMutex` / `ContentionMutex` | Concurrent PSO cache hits take shared lock; async worker compilation (`compile_graphics_async`) runs strictly **outside** all locks before brief exclusive insertion (`ADR-028`). |
| **Level 0.5** | `KernelRuntime` | `ContentionMutex` | Lifecycle state transitions (`shutting_down_`). Released before blocking thread/I/O drains. |
| **Level 0.6** | `GpuQueueContext` (`Direct`, `Compute`, `Copy`) | Per-Queue `ContentionMutex` | Strictly ordered **`Direct (0) < Compute (1) < Copy (2)`**. Pairs `ExecuteCommandLists` + `Signal(fence, next_epoch)` atomically per queue so fence epochs are strictly monotonic in submission order. Never held during CPU fence waits. |
| **Level 0.65** | `DescriptorSystem` (`CpuDescriptorHeapPool`, `ShaderVisibleDescriptorHeap`) | Per-Heap `ContentionMutex` | Protects generation-checked CPU staging pools and shader-visible bindless/ring head/tail watermarks. |
| **Level 0.68** | `CommandContextPool` | Per-Queue `ContentionMutex` | Protects pooled `(ID3D12CommandAllocator, ID3D12GraphicsCommandList)` recycling strictly after completed fence epoch. |
| **Level 0.7** | `GuestThreadManager` | `ContentionMutex` | Thread registry only; **never** held during `join()`. Acquires `ModuleExecutionLease` (Level 1.5 -> Level 2) before starting OS threads or outside blocking paths. |
| **Level 0.72** | `GpuMemoryManager` | Heap/Suballocator Shard `ContentionMutex` | Protects `DEFAULT` placed suballocator, fenced `UPLOAD` ring, and `READBACK` / `GPU_UPLOAD` registries. |
| **Level 0.8** | `AsyncIoEngine` | `ContentionMutex` | Pre-allocated `IoRequestSlot` pool & priority dispatch state. Pins guest buffers (`VaPinGuard`, Level 2) *before* acquiring slot locks; invokes completion callbacks & `KernelEvent::set()` strictly **outside** all internal locks. |
| **Level 0.9** | `GuestHandleTable` | 32× `alignas(64)` `ContentionSharedMutex` | Pure short metadata leaf: increments intrusive `KernelObject` atomic ref-count under shard lock and drops `KernelObjectRef`s strictly **after** releasing the shard lock. |
| **Level 0.95** | `WaitableObject` | `alignas(64)` `ContentionMutex` | Multi-object waits (`wait_any`, two-phase non-destructive `wait_all`) lock targets in **strictly ascending immutable `object_id` order** (`obj_a->object_id() < obj_b->object_id()`). Sleeps outside all locks via `WaitOnAddress`. |
| **Level 1.0** | `CoherencyTracker` | Shard `ContentionMutex` | Ascending shard index. **Never** held across OS virtual memory syscalls. |
| **Level 1.5** | `ModuleLoader` | `ContentionMutex` | Above Levels 2–3 (`GuestVaManager` / `PhysicalMemoryManager`) and Level 5.5 (`UnwindRegistry`). Never held across guest code execution; `acquire_execution_lease()` increments `active_execution_count` and acquires a `VaPinGuard` before releasing the lock. |
| **Level 2.0** | `GuestVaManager` | Partition `ContentionSharedMutex` | Strictly ascending `partition_index` when an operation spans multiple partitions. |
| **Level 3.0** | `PhysicalMemoryManager` | Shard `ContentionMutex` | Ascending shard index. |
| **Level 4.0** | `PersistentBackingArena` | Central Shard `ContentionMutex` | Ascending shard index. Thread-local cache (`TLC`) fast path requires **zero locks**. |
| **Level 5.0** | `RetirementManager` | `ContentionMutex` | **Mandatory Invariant:** Ready reclamation callbacks (`reclaim_fn`) are moved into a local stack vector and invoked **after releasing** `RetirementManager`'s lock so callbacks freeing VA/physical/arena resources (Levels 2–4) can **never** cause lock-order inversion! |
| **Level 5.5 (Leaf)** | `UnwindRegistry`, `CpuCompletionTimeline`, `FrameTelemetryCollector`, `FramePacer` | `ContentionMutex` | Leaf locks around registered `RtlAddFunctionTable` handles, out-of-order CPU ticket sets, and bounded telemetry rings (`FramePacer` waits strictly outside all locks via DXGI waitable handle + high-res timer). |
| **Level 6.0 (Leaf)** | `MemoryBudgetTracker`, `OsMemoryCallCounts`, `DiagnosticsSystem`, `GuestTlsManager`, `MultiDomainTimelineHost` | Atomic counters / leaf slot lock | Acquires zero lower locks (`MultiDomainTimelineHost` epochs are lock-free atomics). |

---

## 3. Structural Partitioning Patterns

### 3.1 Partitioned Sorted Flat-Range VMA & Sharded Tables (`ADR-009`)
- `GuestVaManager` partitions the guest aperture into `K` cache-line-aligned (`alignas(64)`) partitions (default `16`, configurable including `1` for contention baseline measurement).
- Each partition owns a `ContentionSharedMutex` and a sorted non-overlapping `std::vector<VaSegment>`.
- Multi-partition operations acquire locks strictly in ascending `partition_index` order, preventing deadlocks while avoiding global `SRWLOCK` cache-line bouncing across multi-CCD CPUs (e.g., Ryzen 9 9950X3D).

### 3.2 Bounded Thread-Local Caches & Staging Arenas
- `PersistentBackingArena` pairs sharded central free lists with **hard-capped thread-local caches** (`max_thread_cache_bytes`), guaranteeing O(1) lock-free allocation on cache hits while preventing unbounded per-thread memory hoarding via automatic spill-back, explicit `flush_current_thread_cache()`, and deterministic thread-exit cleanup.
- Future command IR packets, CPU staging descriptors, and barrier lists follow the same thread-local bump-arena pattern.

### 3.3 Immutable Published Tables (Copy-on-Write / Versioned Snapshots)
- Read-mostly runtime state (loaded module tables, PSO caches, static descriptor tables, host capability records) uses release/acquire published immutable snapshots retired via `RetirementManager`.

### 3.4 Fast-Path Diagnostics Discipline (Foundation Zero)
- `DiagnosticsSystem::should_log(LogLevel)` reads `std::atomic<LogLevel>` with `std::memory_order_relaxed` on the fast path: zero locks, zero heap allocations (`1.84 ns/op` `[VERIFIED]` in Foundation Zero benchmarks).

---

## 4. Multi-Domain Timeline-Fence Epoch Retirement

In a CPU/GPU runtime, a resource may be referenced concurrently across multiple asynchronous execution domains (`CompletionDomainType::{Cpu, GraphicsQueue, ComputeQueue, CopyQueue}`) that advance **out of order** relative to one another.

```mermaid
sequenceDiagram
    participant CPU as CPU Worker / Renderer
    participant Retire as Subsystem 5 (RetirementManager)
    participant Domains as ITimelineProvider (Cpu/Gfx/Compute/Copy)
    participant Reclaim as Level 2-4 Reclaim Callback

    CPU->>Retire: retire(resource_key, [FenceDependency...], reclaim_fn)
    Note over Retire: Rejects duplicate active resource_key; supports cancel(RetireHandle)
    Domains-->>Retire: Domains advance independently (out-of-order)
    CPU->>Retire: poll()
    Note over Retire: Under Level 5 lock: move ready callbacks to local stack vector
    Note over Retire: RELEASE Level 5 lock!
    Retire->>Reclaim: Invoke reclaim_fn() outside lock (safe to acquire Levels 2-4)
```

### Multi-Domain Retirement Invariants
- **Independent 64-bit Timelines:** Each domain (`Cpu`, `GraphicsQueue`, `ComputeQueue`, `CopyQueue`) maintains a strictly monotonic `std::uint64_t` completed epoch (`ITimelineProvider`, implemented in Milestone 2 via `SyntheticTimelineProvider` and backed by `ID3D12Fence` in Milestone 5).
- **All-Dependencies Satisfaction:** A retired resource is reclaimed if and only if **every** `FenceDependency{domain, required_epoch}` in its dependency list satisfies `completed_epoch(domain) >= required_epoch`.
- **Safe Lifecycle Controls:** Supports generational `RetireHandle` cancellation (`cancel()`), rejects duplicate active retirement of the same `resource_key`, and executes `reclaim_fn` **strictly outside** `RetirementManager`'s lock (enforcing the Level 5 -> Level 2–4 hierarchy).
- **No Synchronous Stalls on Free:** Normal resource release never calls `WaitForSingleObject` on a GPU fence.

---

## 5. Formal Ordering Requirement for Any Future Lock-Free Primitive

When a future milestone proposes an atomic/lock-free mechanism (beyond simple relaxed telemetry counters or the `should_log()` threshold):
1. **Benchmark Justification:** Show measured contention (`LockContentionSnapshot`) under realistic thread counts (4–32 threads) proving that sharded locks or thread-local arenas are insufficient.
2. **Written Memory-Ordering Proof:** Document the exact `happens-before` chain (`release` synchronizes-with `acquire`), prove absence of ABA hazards, and state the reclamation epoch bound.
3. **Stress Verification:** Pass repeated multi-threaded stress tests (`ctest --repeat until-fail:5`) and AddressSanitizer (`msvc-asan`) before merge.

---

## 6. Deterministic Frame-Pacing Principles

1. **Bounded In-Flight Frame Depth:** Cap CPU-ahead-of-GPU buffering via `DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT` (typically 2 frames).
2. **Coalesced Submission Windows:** Batch worker command lists per natural pass or guest fence boundary.
3. **Background Work Isolation:** Isolate shader compilation, PSO creation, and cold asset demotion on dedicated lower-priority worker pools.
4. **Monotonic QPC Timebase:** All pacing, timeout, and profiling calculations use `pz::core::MonotonicClock` (overflow-free QPC nanosecond conversion).
