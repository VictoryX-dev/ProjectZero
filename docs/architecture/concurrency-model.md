# Project Zero — Concurrency & Synchronization Architecture

> **Authority:** Formalizes `ADR-004` from [foundation-zero-spec.md](foundation-zero-spec.md).
> **Goal:** Achieve predictable, linear multi-core scaling on modern x86-64 CPUs (8–32+ hardware threads) with deterministic frame pacing and zero data races.

---

## 1. Core Concurrency Invariants

1. **No Global Runtime Mutexes:** No hot-path subsystem (memory lookup, descriptor staging, command recording, diagnostics, or resource tracking) may serialize unrelated threads behind a single global lock.
2. **No Speculative Lock-Free Code:** Lock-free data structures (`std::atomic` CAS loops, lock-free queues, hazard pointers) are **prohibited by default**. They may be introduced *only* when:
   - Microbenchmarks demonstrate measurable lock contention on the target path, **and**
   - The implementation includes a written memory-ordering proof (`acquire`/`release`, `seq_cst`, or ABA-safety invariant) reviewed independently by independent verification.
3. **Explicit Ownership Over Shared Mutable State:** Prefer single-writer / thread-local ownership, sharded arenas, and immutable published snapshots over fine-grained mutable sharing.
4. **Epoch-Based GPU/CPU Retirement:** Resource destruction is governed exclusively by monotonically advancing `uint64_t` timeline epochs, eliminating reference-count races and premature frees.

---

## 2. Structural Partitioning Patterns

### 2.1 Sharded Tables & Interval Partitioning
Where multiple threads must query or update shared metadata (such as guest VA ranges or coherency region states):
- Partition the address space into fixed-size power-of-two shards (e.g., 64 or 256 shards indexed by high address bits, cache-line padded to `alignas(64)` to prevent false sharing).
- Each shard owns its own lightweight `std::shared_mutex` or reader-optimized snapshot lock.
- Lock ordering across multiple shards (e.g., for a range spanning two shards) is **strictly ascending by shard index**, making deadlock structurally impossible.

### 2.2 Thread-Local Staging Arenas
For high-frequency allocations (command IR packets, CPU staging descriptors, temporary barrier lists, diagnostic scratch formatting):
- Each worker/recording thread owns a thread-local bump-pointer arena backed by `pz::platform::vm` reservations.
- Allocations are O(1) pointer increments with **zero locks** and **zero cross-core cache-line bouncing**.
- Arenas are reset in bulk once the frame or timeline epoch associated with their submission completes.

### 2.3 Immutable Published Tables (Copy-on-Write / Versioned Snapshots)
For read-mostly runtime state (loaded module tables, pipeline state object (PSO) caches, static descriptor tables, host capability records):
- Writers construct a new immutable table or append to a write-once slab, then publish the new version with `memory_order_release`.
- Readers load the pointer/index with `memory_order_acquire` and read lock-free with zero contention.
- Retired table versions are freed via the epoch retirement queue (Section 3).

### 2.4 Fast-Path Diagnostics Discipline (Implemented in Foundation Zero)
In `pz::core::DiagnosticsSystem`:
- `should_log(LogLevel)` reads `std::atomic<LogLevel>` with `std::memory_order_relaxed` on the fast path.
- Suppressed log calls perform **zero locks**, **zero heap allocations**, and **zero string formatting**.
- Active log emission acquires the sink's internal lock only after passing the atomic filter.

---

## 3. Timeline-Fence Epoch Retirement

In a CPU/GPU runtime, a resource created or unbound on CPU thread `T` at time `t` may still be read by GPU commands submitted at `t` until the GPU completes execution milliseconds later.

```mermaid
sequenceDiagram
    participant CPU as CPU Worker / Renderer
    participant Retire as Subsystem 5 (Retirement Queue)
    participant Queue as Subsystem 9 (D3D12 Queue)
    participant GPU as GPU Timeline Fence

    CPU->>Queue: Submit Command List Batch (Epoch N)
    Queue->>GPU: Signal Fence(N)
    CPU->>Retire: Retire(Resource R, Epoch N)
    Note over Retire: R remains alive while completed_epoch < N
    GPU-->>Queue: Fence reaches N
    Queue->>Retire: Advance completed_epoch = N
    Retire->>Retire: Reclaim R deterministically
```

### Epoch Invariants
- **Monotonic 64-bit Timelines:** Every GPU queue (Direct, Compute, Copy) owns a dedicated `ID3D12Fence` with a strictly increasing `std::uint64_t` counter (`0` = initial, never wraps in practice over centuries of operation).
- **Per-Thread Retirement Queues:** Threads push retired handles into thread-local or sharded retirement rings tagged with `(timeline_id, required_epoch)` rather than contending on a single global retirement mutex.
- **Deterministic Reclamation:** At well-defined frame boundaries (or when memory pressure crosses a high-water mark), Subsystem 5 polls `ID3D12Fence::GetCompletedValue()` once per queue and reclaims all items with `required_epoch <= completed_epoch`.
- **No Synchronous Stalls on Free:** Normal resource release never calls `WaitForSingleObject` on a GPU fence. Blocking waits occur only on explicit guest synchronization calls, swap-chain pacing, or runtime shutdown.

---

## 4. Formal Ordering Requirement for Any Future Lock-Free Primitive

When a future milestone proposes an atomic/lock-free mechanism (beyond simple relaxed telemetry counters or the `should_log()` threshold):
1. **Benchmark Justification:** Show measured contention under realistic thread counts (4–16 threads) proving that sharded locks or thread-local arenas are insufficient.
2. **Written Memory-Ordering Proof:** Document the exact `happens-before` chain (which `release` store synchronizes-with which `acquire` load), prove absence of ABA hazards, and state the reclamation epoch bound.
3. **Stress Verification:** Pass repeated multi-threaded stress tests (`ctest --repeat until-fail:5` and AddressSanitizer/ThreadSanitizer where supported) before merge.

---

## 5. Deterministic Frame-Pacing Principles

Frame-time stability (99th-percentile frame time) matters as much as average throughput:

1. **Bounded In-Flight Frame Depth:** Limit CPU-ahead-of-GPU buffering to a strict, configurable frame latency cap (typically 2 frames via `DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT`) to prevent input lag and unbounded memory accumulation.
2. **Coalesced Submission Windows:** Avoid micro-submitting command lists on every draw; batch work per natural pass or guest fence boundary so WDDM kernel scheduling overhead stays minimal and predictable.
3. **Background Work Isolation:** Shader compilation, PSO creation, and cold asset demotion execute on dedicated lower-priority worker pools so they never preempt the primary guest simulation or render submission threads.
4. **Monotonic QPC Timebase:** All pacing, timeout, and profiling calculations use `pz::core::MonotonicClock` (`QueryPerformanceCounter` with overflow-free nanosecond conversion), never wall-clock time or uncalibrated `RDTSC`.
