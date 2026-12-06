// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Milestone 11-A endurance harness: the pure parts of pz_m11_endurance (argument parsing, statistics,
// pass criteria, JSON rendering, atomic file write). Nothing in here runs a guest.

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pz::m11e {

enum class Kind : std::uint8_t { Windowed, Console };

[[nodiscard]] std::string_view kind_name(Kind kind) noexcept;

// Gates are numbered 1..10 (G1..G10); 0 means "no gate passed".
inline constexpr int kGateNone = 0;
inline constexpr int kGateMax = 10;
[[nodiscard]] std::string gate_name(int gate);

inline constexpr std::uint32_t kMaxCycles = 1'000'000;
inline constexpr std::size_t kMaxFrameIndices = 64;
inline constexpr std::uint32_t kDefaultCycles = 100;
inline constexpr std::uint32_t kDefaultWarmup = 5;
inline constexpr std::uint32_t kDefaultTimeoutMs = 60'000;

// Fixed pass limits (set by the coordinator before any measurement).
inline constexpr std::int64_t kMaxUserObjectDelta = 0;
inline constexpr std::int64_t kMaxGdiObjectDelta = 0;
inline constexpr std::int64_t kMaxThreadDelta = 0;
inline constexpr std::int64_t kMaxModuleDelta = 0;
// Default-thread-pool workers are grown and retired by the OS on demand, so their number legitimately varies from cycle to
// cycle (measured over a 1000-cycle windowed run: 5 -> 7 at cycle 138 -> 5 at cycle 659, USER objects constant; four diagnosed
// single-thread failures were all pool workers). thread_count_delta therefore judges only the threads that are NOT pool
// workers, and the pool workers get this separate, looser limit: (max over the judged cycles) - (reference) <= 8. A per-cycle
// leak of one blocked worker exceeds 8 within nine cycles, so any measured run (>= 100 cycles) catches it. A short smoke run
// (for example 4 cycles) can NOT catch a pool-worker leak; that is accepted and is why the limit is judged on measured runs.
inline constexpr std::int64_t kMaxPoolWorkerDelta = 8;
inline constexpr std::int64_t kMaxHandleDelta = 8;
inline constexpr double kMaxPrivateSlopeBytesPerCycle = 16.0 * 1024.0;
inline constexpr std::int64_t kMaxPrivateGrowthBytes = 16 * 1024 * 1024;

struct Config {
    std::wstring guest{};
    std::optional<std::wstring> manifest{};
    Kind kind{Kind::Windowed};
    std::uint32_t cycles{kDefaultCycles};
    std::uint32_t warmup{kDefaultWarmup};
    std::optional<std::vector<std::uint64_t>> frames_to_capture{};
    std::optional<std::uint32_t> expect_exit_code{};
    std::optional<int> expect_highest_gate{};  // 1..10
    bool allow_software_adapter{false};
    std::uint32_t timeout_ms{kDefaultTimeoutMs};
    std::optional<std::wstring> out{};
    std::vector<std::wstring> guest_args{};
    // Diagnostic only (never judged): print a process inventory after every cycle (handles by object type, modules
    // loaded/unloaded, heap and virtual-memory summary) as the change against the previous cycle.
    bool inventory{false};
};

[[nodiscard]] std::uint32_t effective_expect_exit_code(const Config& c) noexcept;
[[nodiscard]] int effective_expect_highest_gate(const Config& c) noexcept;
[[nodiscard]] std::vector<std::uint64_t> effective_frames_to_capture(const Config& c);

// Strict parser: unknown options, missing values, malformed or out-of-range numbers, duplicated
// options and cycles < warmup + 2 are errors (the message names the offending option).
[[nodiscard]] std::expected<Config, std::string> parse_arguments(std::span<const std::wstring> args);
[[nodiscard]] std::string_view usage_text() noexcept;

// ---- samples ----------------------------------------------------------------------------------------------

// One window owned by a thread of the sampled process.
struct WindowInfo {
    std::string class_name{};
    bool message_only{false};
};

// One thread of the sampled process (diagnostic inventory; best effort, "unknown" where a query fails).
struct ThreadInfo {
    std::uint32_t tid{0};
    std::uint64_t start_address{0};  // Win32 start address (NtQueryInformationThread ThreadQuerySetWin32StartAddress), 0 if unknown
    std::string module{"unknown"};   // file name of the module containing start_address
    std::uint64_t module_offset{0};  // start_address - module base
    bool gui{false};                 // GetGUIThreadInfo succeeded
    bool pool_worker{false};         // start_address equals the measured default-thread-pool worker start address
    std::vector<WindowInfo> windows{};
};

struct ProcessState {
    std::uint32_t handles{0};
    std::uint32_t user_objects{0};
    std::uint32_t gdi_objects{0};
    std::uint32_t threads{0};
    std::uint32_t pool_worker_threads{0};  // threads whose start address is the measured pool worker address
    std::uint32_t other_threads{0};        // threads - pool_worker_threads
    std::uint32_t gui_pool_worker_threads{0};  // pool workers whose GUI flag is set (each GUI thread carries one USER object)
    std::uint32_t gui_other_threads{0};        // other threads whose GUI flag is set
    bool pool_classified{false};           // false: the pool address could not be measured; every thread counts as "other"
    std::uint32_t modules{0};
    std::uint64_t private_bytes{0};
    std::uint64_t working_set{0};
    std::vector<ThreadInfo> thread_inventory{};  // every thread of the process at sampling time
};

// Measures the Win32 start address of a default-thread-pool worker: submits one callback with TrySubmitThreadpoolCallback, lets it
// query its own start address and waits for it. Idempotent; returns whether the address is known. Never guesses from a module name
// or a fixed offset. Call once at tool start, before the first sample.
[[nodiscard]] bool measure_pool_worker_start_address();
[[nodiscard]] bool pool_worker_classification_available() noexcept;

// Samples the calling process (called after the guest run of the cycle was torn down).
[[nodiscard]] std::expected<ProcessState, std::string> sample_process_state();

// Diagnostic inventory of the calling process (--inventory; never judged). Documented calls only: handles are found
// with GetHandleInformation over the handle value range and typed with NtQueryObject(ObjectTypeInformation); heaps
// with GetProcessHeaps + HeapSummary; memory with VirtualQuery.
struct ProcessInventory {
    std::vector<std::pair<std::string, std::uint32_t>> handle_types{};  // type name -> count, sorted by name
    std::uint32_t handles_found{0};
    std::vector<std::string> modules{};  // module base names (lower case), sorted
    std::uint32_t heaps{0};
    std::uint64_t heap_allocated{0};  // all process heaps: HEAP_SUMMARY::cbAllocated
    std::uint64_t heap_committed{0};  // all process heaps: HEAP_SUMMARY::cbCommitted
    std::uint64_t default_heap_allocated{0};
    std::uint64_t default_heap_committed{0};
    std::uint64_t vm_private_committed{0};  // MEM_COMMIT regions by type
    std::uint64_t vm_mapped_committed{0};
    std::uint64_t vm_image_committed{0};
    std::uint32_t vm_private_regions{0};
};
[[nodiscard]] ProcessInventory sample_inventory();
// One line per non-empty part: handle types whose count changed, modules added/removed, heap and memory deltas.
[[nodiscard]] std::string format_inventory_delta(const ProcessInventory& before, const ProcessInventory& now);
[[nodiscard]] std::string format_inventory(const ProcessInventory& inv);

struct FrameSample {
    std::uint64_t present_index{0};
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::uint64_t fnv1a64{0};
};

struct CycleSample {
    std::uint32_t cycle{0};  // 1-based
    std::int64_t wall_us{0};
    int highest_gate{kGateNone};
    bool has_exit{false};
    std::string exit_reason{"none"};
    bool exit_normal{false};  // ReturnedFromEntry or ExitRequested, and no fault
    std::uint32_t exit_code{0};
    std::uint64_t stranded_threads{0};
    std::vector<int> failed_gates{};  // gate numbers in state Failed
    std::string run_error{};          // infrastructure failure of the runner for this cycle
    std::vector<FrameSample> frames{};
    ProcessState process{};
    std::uint32_t window_provider_live{0};
    std::uint32_t dxgi_bridge_live{0};
    // V3B-17 measurement (not judged): GuestExitStatus::unreleased_host_objects of the cycle's guest.
    bool unreleased_evaluated{false};
    std::uint64_t unreleased_host_objects{0};
    std::string unreleased_by_kind{};  // "kind=n kind=n ..."
};

// ---- statistics -------------------------------------------------------------------------------------------

// Nearest-rank percentile of an ascending-sorted, non-empty sample: the value at 1-based rank
// ceil(permille * n / 1000) (clamped to at least 1). permille 500 = P50, 999 = P99.9.
[[nodiscard]] std::optional<std::int64_t> percentile_nearest_rank(std::span<const std::int64_t> sorted, std::uint32_t permille);

struct CycleTimeStats {
    std::size_t count{0};
    std::int64_t min{0};
    std::int64_t p50{0};
    std::int64_t p95{0};
    std::int64_t p99{0};
    std::int64_t p999{0};
    std::int64_t max{0};
};
[[nodiscard]] std::optional<CycleTimeStats> summarize_cycle_times(std::vector<std::int64_t> values);

struct Regression {
    std::size_t count{0};
    double slope{0.0};
    double intercept{0.0};  // value at x = 0 of the same x axis the caller supplied
};
// Ordinary least squares y = intercept + slope * x. nullopt if fewer than two points or all x equal.
[[nodiscard]] std::optional<Regression> least_squares(std::span<const double> xs, std::span<const double> ys);

// ticks * 1'000'000 / frequency without overflow; nullopt if frequency is 0 or the result does not fit.
[[nodiscard]] std::optional<std::int64_t> ticks_to_microseconds(std::int64_t ticks, std::int64_t frequency);

// ---- criteria ---------------------------------------------------------------------------------------------

struct Criterion {
    std::string name{};
    std::string limit{};
    std::string observed{};
    bool passed{false};
};

struct MemorySummary {
    bool evaluated{false};
    std::uint32_t first_cycle{0};
    std::uint32_t reference_cycle{0};
    std::uint32_t last_cycle{0};
    std::uint64_t first_bytes{0};
    std::uint64_t reference_bytes{0};
    std::uint64_t last_bytes{0};
    std::optional<Regression> regression{};  // x = cycle number over cycles warmup+1..cycles
};

struct Analysis {
    std::vector<Criterion> criteria{};
    std::optional<CycleTimeStats> cycle_time_us{};  // cycles warmup+1..cycles
    MemorySummary memory{};
    bool passed{false};  // every criterion passed
};

[[nodiscard]] Analysis analyze(const Config& config, std::span<const CycleSample> samples);

// ---- failure diagnostics (only produced when a thread_count / user_objects criterion fails) -----------------

inline constexpr std::uint32_t kSettleDelayMs = 500;

struct FailureDiagnostics {
    std::uint32_t reference_cycle{0};
    std::uint32_t last_cycle{0};
    ProcessState reference{};
    ProcessState last{};
    bool has_settled{false};  // NON-JUDGED observation taken kSettleDelayMs after the judged sample
    ProcessState settled{};
};

// Present only if user_objects_delta or thread_count_delta failed with enough samples to judge them.
[[nodiscard]] std::optional<FailureDiagnostics> build_failure_diagnostics(const Config& config, const Analysis& analysis,
                                                                          std::span<const CycleSample> samples);
// One line per thread: tid, start module+offset, GUI flag, owned windows.
[[nodiscard]] std::string format_thread_inventory(std::span<const ThreadInfo> threads);
// Multi-line human-readable report: judged vs settled counts, threads new relative to the reference sample.
[[nodiscard]] std::string format_failure_diagnostics(const FailureDiagnostics& d);
// Threads of `now` whose id is absent from `before`.
[[nodiscard]] std::vector<ThreadInfo> new_threads(std::span<const ThreadInfo> before, std::span<const ThreadInfo> now);

// ---- JSON / files -----------------------------------------------------------------------------------------

// Escapes `s` (UTF-8) for use inside a JSON string literal (no surrounding quotes).
[[nodiscard]] std::string json_escape(std::string_view s);
// UTF-16 to UTF-8; fails on unpaired surrogates.
[[nodiscard]] std::optional<std::string> wide_to_utf8(std::wstring_view s);

struct AdapterInfo {
    std::string description{};  // empty: not reported
    std::string klass{"not_reported"};  // "hardware" | "software" | "not_reported"
};

struct ReportInput {
    std::string tool{"pz_m11_endurance"};
    std::string git_commit{"unknown"};
    Config config{};
    AdapterInfo adapter{};
    std::string debug_layer_evidence{};  // G5 "graphics.debug_layer_enabled" value, empty if absent
    std::vector<CycleSample> samples{};
    Analysis analysis{};
    std::optional<FailureDiagnostics> failure_diagnostics{};  // rendered only when present
};

[[nodiscard]] std::expected<std::string, std::string> render_json(const ReportInput& input);

// Writes `<path>.tmp` then renames it over `path`. The temporary file is removed on failure.
[[nodiscard]] std::expected<void, std::string> write_file_atomic(const std::wstring& path, std::string_view content);

}  // namespace pz::m11e
