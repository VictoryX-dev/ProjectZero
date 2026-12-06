// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Milestone 11-A, work package G: progressive application gates G1-G10 (ADR-059).
//
// A gate is Passed, Failed or NotReached. Once a gate has failed every later gate is
// NotReached, and no gate may pass on mocked or placeholder behaviour: G1 and G2 are
// evaluated from the image file itself, G3-G7 are pure evaluators over facts that a real
// guest run (phase 2) observed, and G8-G10 are never part of M11-A.

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "pz/abi/abi_provider.hpp"
#include "pz/abi/import_ledger.hpp"
#include "pz/core/error.hpp"
#include "pz/exec/host_imports.hpp"
#include "pz/exec/pe_parser.hpp"

namespace pz::app {

// ---------------------------------------------------------------------------------------
// Minimal strict JSON reader (objects, arrays, strings, numbers, booleans, null).
// Rejects: trailing commas, comments, trailing garbage, duplicate object keys, control
// characters in strings, invalid escapes and surrogates, invalid UTF-8, leading zeros,
// nesting deeper than kMaxDepth, documents larger than kMaxDocumentBytes. A leading UTF-8
// byte order mark is skipped. Numbers keep their lexeme in Value::text.
// ---------------------------------------------------------------------------------------
namespace json {

inline constexpr std::size_t kMaxDepth = 32;
inline constexpr std::size_t kMaxDocumentBytes = 16u * 1024u * 1024u;

enum class Kind : std::uint8_t { Null, Bool, Number, String, Array, Object };

struct Value {
    Kind kind{Kind::Null};
    bool boolean{false};
    std::string text{};              // String content or Number lexeme.
    std::vector<Value> items{};      // Array elements or Object member values.
    std::vector<std::string> keys{}; // Object member names, parallel to items.

    [[nodiscard]] const Value* find(std::string_view key) const noexcept;
    [[nodiscard]] bool is_string() const noexcept { return kind == Kind::String; }
};

[[nodiscard]] std::expected<Value, std::string> parse(std::string_view document);

// Returns `s` as a JSON string literal including quotes. Control characters are escaped and
// invalid UTF-8 bytes are replaced by U+FFFD so the output is always valid UTF-8 JSON.
[[nodiscard]] std::string quote(std::string_view s);

}  // namespace json

// ---------------------------------------------------------------------------------------
// Primitives
// ---------------------------------------------------------------------------------------

// SHA-256 through the Windows CNG API (BCrypt). Returns 64 lowercase hex digits.
[[nodiscard]] core::Result<std::string> sha256_hex(std::span<const std::byte> data) noexcept;

// Reads a whole file, failing with an explicit error when it exceeds `max_bytes`.
[[nodiscard]] core::Result<std::vector<std::byte>> read_file_bounded(
    const std::filesystem::path& path, std::uint64_t max_bytes) noexcept;

[[nodiscard]] std::uint32_t crc32_ieee(std::span<const std::byte> data) noexcept;
[[nodiscard]] std::uint32_t crc32_ieee_update(std::uint32_t crc, std::span<const std::byte> data) noexcept;
[[nodiscard]] std::uint32_t adler32(std::span<const std::byte> data) noexcept;
[[nodiscard]] std::uint64_t fnv1a64(std::span<const std::uint8_t> data) noexcept;

[[nodiscard]] std::string utc_now_iso8601();
[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path);

// ---------------------------------------------------------------------------------------
// RGBA8 images: statistics, differential, PNG
// ---------------------------------------------------------------------------------------

struct RgbaImage {
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::vector<std::uint8_t> rgba{};  // width * height * 4 bytes, row-major, R G B A.

    // Valid when both dimensions are non-zero, within kMaxDimension, and rgba has the exact size.
    [[nodiscard]] bool valid() const noexcept;
    static constexpr std::uint32_t kMaxDimension = 16384;
};

struct ImageStats {
    std::uint64_t pixel_count{0};
    std::uint64_t distinct_colors{0};
    std::uint32_t modal_color_rgba{0};      // R in the most significant byte.
    std::uint64_t modal_pixel_count{0};
    std::uint64_t differing_from_modal{0};  // pixel_count - modal_pixel_count
    std::uint64_t fnv1a64{0};               // over the raw RGBA8 bytes
    // "Non-uniform" (G7): at least 2 distinct colours AND at least 1 % of the pixels differ
    // from the modal colour (computed with integers: differing * 100 >= pixel_count).
    bool non_uniform{false};
};

[[nodiscard]] core::Result<ImageStats> analyze_rgba8(const RgbaImage& image) noexcept;

struct ImageDiff {
    std::uint64_t pixel_count{0};
    std::uint8_t max_channel_difference{0};
    std::uint64_t mismatching_pixels{0};  // pixels with any channel difference > tolerance
    bool within_tolerance{false};         // mismatching_pixels == 0
};

// Both images must be valid and have identical dimensions (otherwise an error is returned).
[[nodiscard]] core::Result<ImageDiff> diff_rgba8(
    const RgbaImage& actual, const RgbaImage& reference, std::uint8_t per_channel_tolerance) noexcept;

// Uncompressed PNG (stored deflate blocks), 8-bit RGBA, no interlace, filter type 0.
[[nodiscard]] core::Result<std::vector<std::byte>> encode_png_rgba8(const RgbaImage& image) noexcept;
[[nodiscard]] core::Status write_png_rgba8(
    const std::filesystem::path& path, const RgbaImage& image) noexcept;
// Decoder-side validation of PNG data produced by encode_png_rgba8: signature, chunk order,
// IHDR, CRC-32 of every chunk, zlib header, stored blocks, Adler-32, row filter bytes, exact
// decoded size. Returns the decoded pixels. Does not implement compressed deflate.
[[nodiscard]] core::Result<RgbaImage> decode_png_rgba8_stored(std::span<const std::byte> png) noexcept;

// ---------------------------------------------------------------------------------------
// Gate data model
// ---------------------------------------------------------------------------------------

enum class GateId : std::uint8_t { G1 = 0, G2, G3, G4, G5, G6, G7, G8, G9, G10 };
inline constexpr std::size_t kGateCount = 10;

enum class GateState : std::uint8_t { Passed, Failed, NotReached };

[[nodiscard]] std::string_view to_string(GateId id) noexcept;
[[nodiscard]] std::string_view to_string(GateState state) noexcept;

struct GateDiagnostic {
    std::string code{};
    std::string message{};
    std::string module{};  // Import module, when the record concerns an import.
    std::string symbol{};  // Import symbol ("#<ordinal>" for ordinal imports), when applicable.
    // How many failed checks this record stands for. 1 for an ordinary record; more only for a record that
    // summarises checks the report does not list one by one ("N more ... not listed"), so that the failed
    // check totals of the report (AppGateReport::failed_check_counts) are the true ones, not the listed ones.
    std::uint64_t represents{1};
};

struct GateResult {
    GateId id{GateId::G1};
    GateState state{GateState::NotReached};
    std::string summary{};
    std::vector<std::pair<std::string, std::string>> evidence{};  // ordered key/value pairs
    std::vector<GateDiagnostic> diagnostics{};

    void add_evidence(std::string key, std::string value);
    void add_diagnostic(std::string code, std::string message, std::string module = {}, std::string symbol = {},
                        std::uint64_t represents = 1);
    // The failed checks of this gate: the sum of GateDiagnostic::represents. A Failed gate that carries no
    // diagnostic counts as one failed check (its own failure); a gate that is not Failed counts 0.
    [[nodiscard]] std::uint64_t failed_checks() const noexcept;
};

[[nodiscard]] GateResult make_not_reached(GateId id, std::string summary);

// How the guest died (observed by the phase 2 guest run).
struct GuestFaultFacts {
    std::uint32_t fault_code{0};
    std::uint64_t address{0};
    std::string description{};
};

struct AppGateReport {
    std::string input_path{};
    std::string manifest_path{};
    std::string runtime_baseline_commit{};  // Supplied by the caller (the build's git commit).
    std::string started_utc{};
    std::string finished_utc{};
    std::array<GateResult, kGateCount> gates{};
    // Set by AppCompatGate::complete_report when the guest faulted although G3..G7 all passed,
    // i.e. the fault happened after the first valid frame. No M11-A gate fails in that case,
    // but the fault must not be silent.
    std::optional<GuestFaultFacts> fault_after_last_gate{};
    // Every guest fault complete_report saw, whether or not a gate could record it (e.g. when G1/G2
    // did not pass, the sequencing rule keeps G3..G7 NotReached). guest_fault_gate names where it
    // was attributed: "G3".."G7", "after_last_gate", "after_last_applicable_gate" (every applicable
    // gate passed and the later ones are NotReached because they do not apply, e.g. G5..G7 of a
    // non-graphics application: they are never rewritten to Failed, W2B-12), or
    // "unattributed (blocked by <gate>: <state>)".
    std::optional<GuestFaultFacts> guest_fault{};
    std::string guest_fault_gate{};
    // Report-level verdict (W2B-13): the guest ended by an unhandled fault, whichever gate (if any)
    // holds the fault. Gate states stay as measured: a guest that presented a valid frame and then
    // faulted did pass G7, but its run is not clean (pz_app_gate_runner exits 4 instead of 0).
    bool guest_ended_by_fault{false};
    // Diagnostic classification of the whole run (owner's decision: the graphics and frame gates are judged when
    // diagnostics.textureSwizzle is supplied, and the run stays explicitly diagnostic). Non-empty when diagnostic
    // parameters were SUPPLIED for the run, whether or not a texture used them: names the values, the number of
    // layouts addressed under them, and that they are not verified against console hardware and the run is not
    // evidence of console compatibility. It is not a gate failure and changes no gate state; the gates are what
    // they measured. A diagnostic run is never an ordinary pass: report_to_json writes run_classification
    // "diagnostic" and the marker, and pz_app_gate_runner exits 6 instead of 0.
    std::string diagnostic_marker{};
    [[nodiscard]] bool diagnostic_run() const noexcept { return !diagnostic_marker.empty(); }
    // True when the guest's D3D12 device ran on a software adapter that the caller explicitly
    // allowed (--allow-software-adapter); every G5..G7 result then carries adapter.class=software.
    bool software_rasterized{false};
    // True when guest code was executed (GuestProcess::run). Never true unless G1 and G2 passed.
    bool guest_executed{false};
    // Guest threads left running (stranded) when the run ended. When non-zero the runtime, the
    // window provider, the DXGI bridge and the capture sink of the run were deliberately leaked for
    // the life of the host process (providers_leaked) and later gate runs in this process are
    // refused. stranded_threads_gate names where GUEST_THREADS_STRANDED was recorded, like
    // guest_fault_gate ("G3".."G7", "after_last_gate", "after_last_applicable_gate" or
    // "unattributed (...)").
    std::size_t stranded_threads{0};
    bool providers_leaked{false};
    std::string stranded_threads_gate{};

    // Initializes all ten gates to NotReached ("not evaluated") and stamps started_utc.
    static AppGateReport begin(std::string input_path, std::string runtime_baseline_commit);

    // Stores `result` as the result of its gate, enforcing the sequencing rule: a gate can
    // only be Passed or Failed when every earlier gate is Passed. Otherwise the stored result
    // is NotReached, with the summary "blocked by <gate>" and no evidence.
    void record(GateResult result);
    // The one exception to the sequencing rule: G2 is a static audit of the parsed image's imports (nothing of the
    // guest runs), so when G1 Failed although the image parsed it is still evaluated and stored with its real
    // state, to report every failed check of one run. Only G2 and only behind a Failed G1 are accepted (anything
    // else goes through record()). It never makes a later gate reachable: G3..G7 stay blocked by G1, and
    // passed_through(G2) stays false, so no execution permit can follow from it.
    void record_static_audit_after_failed_g1(GateResult result);
    // Failed checks per Failed gate, in gate order (GateResult::failed_checks), and their sum.
    [[nodiscard]] std::vector<std::pair<GateId, std::uint64_t>> failed_check_counts() const;
    [[nodiscard]] std::uint64_t failed_check_total() const noexcept;

    // True when no gate Failed and G1 passed. This does NOT mean the application passed: gates
    // that were NotReached are not counted, so a report where only G1 passed (and everything else
    // is NotReached) also returns true. Use highest_passed_gate() / passed_through() to ask how
    // far the application actually got.
    [[nodiscard]] bool all_evaluated_gates_passed() const noexcept;
    // The last gate of the unbroken run of Passed gates starting at G1; nullopt if G1 did not pass.
    [[nodiscard]] std::optional<GateId> highest_passed_gate() const noexcept;
    // True iff every gate from G1 up to and including `gate` is Passed.
    [[nodiscard]] bool passed_through(GateId gate) const noexcept;
    [[nodiscard]] std::size_t count(GateState state) const noexcept;
    // Stamps finished_utc.
    void finish();
};

// ---------------------------------------------------------------------------------------
// G1 inputs/outputs
// ---------------------------------------------------------------------------------------

struct AuthorizationManifest {
    std::string name{};
    std::string origin{};
    std::string license{};
    std::string sha256{};  // lowercase hex
};

// Strict parse of the manifest JSON. All four fields must be non-empty strings; sha256 must be
// 64 hex digits. Extra members are ignored. The error text names the first problem found.
[[nodiscard]] std::expected<AuthorizationManifest, std::string> parse_authorization_manifest(
    std::string_view document);

// Default manifest location for an image: <image path without extension>.manifest.json
[[nodiscard]] std::filesystem::path default_manifest_path(const std::filesystem::path& exe) noexcept;

struct GuestImage {
    std::filesystem::path path{};
    std::uint64_t file_size_bytes{0};
    std::string sha256{};
    exec::ParsedPeImage pe{};
    // The exact bytes that were hashed (sha256) and parsed (pe). The guest-run path executes these
    // bytes, never a second read of the file (no TOCTOU between G1 and load).
    std::vector<std::byte> file_bytes{};
};

struct G1Output {
    GateResult result{};
    std::optional<GuestImage> image{};  // Present whenever the file parsed as a PE32+ image.
};

// ---------------------------------------------------------------------------------------
// G2: import resolution
// ---------------------------------------------------------------------------------------

// Phase 2 supplies the import ledger here. Returning nullopt means "not classified". When a
// classifier is supplied G2 additionally reports per-disposition totals, and any import the
// classifier marks Rejected fails the gate.
using ImportClassifier = std::function<std::optional<abi::ImportDisposition>(
    std::string_view module, std::string_view symbol, std::uint16_t ordinal, bool by_ordinal)>;

struct G2Options {
    // Maximum unresolved/rejected imports listed individually; one extra "N more" record follows.
    std::size_t max_listed_diagnostics{64};
};

// ---------------------------------------------------------------------------------------
// G3-G7 observed facts (filled by the phase 2 guest run; evaluated here)
// ---------------------------------------------------------------------------------------

struct EntryFacts {  // G3
    bool entry_invoked{false};
    bool on_guest_main_thread{false};  // dedicated guest thread, not the embedder's thread
    std::uint32_t guest_thread_id{0};
    bool image_has_static_tls{false};
    bool static_tls_initialized{false};
    std::int32_t tls_slot{-1};
    std::uint32_t tls_callbacks_run{0};
    std::uint32_t initializer_tables_started{0};    // _initterm_e / _initterm tables entered
    std::uint32_t initializer_tables_completed{0};
    std::uint32_t initializer_entries_run{0};
    // The image imports _initterm or _initterm_e from the C runtime (ucrtbase or an api-ms-win-crt
    // set): its CRT startup runs its initializer tables through them, so an entry point that ran
    // without starting a table did not initialize the image (G3_INITIALIZERS_NOT_STARTED).
    bool image_imports_initializers{false};
    bool first_service_event_reached{false};  // first G4 event observed
    bool exited_normally{false};
    // TLS callbacks are only observable through the loader's deferred-callback record; false =
    // the three tls_callbacks_* values are not measurements (reported as such, never as "0 ran").
    bool tls_callbacks_observable{false};
    std::uint32_t tls_callbacks_in_image{0};    // entries in the image's TLS callback array
    std::uint32_t tls_callbacks_thread_id{0};   // thread the process-attach callbacks ran on (0 = none ran)
    std::string exit_reason{};  // e.g. "ExitRequested", "UnhandledFault", "Timeout" (evidence only)
    std::uint32_t exit_code{0};
    std::optional<GuestFaultFacts> fault{};
};

struct ServiceRejection {
    std::string module{};
    std::string symbol{};
    std::string message{};
    std::uint64_t represents{1};  // > 1 for a "N more not listed" record (GateDiagnostic::represents)
};

struct ServiceFacts {  // G4
    bool windowed_application{false};
    std::uint64_t heap_calls{0};
    std::uint64_t file_calls{0};
    std::uint64_t thread_calls{0};
    std::uint64_t other_service_calls{0};
    // Calls a console title made into the console runtime modules (game runtime initialization and
    // area queries, console device creation): system-service activity like the counts above.
    std::uint64_t console_runtime_calls{0};
    std::uint64_t window_classes_registered{0};
    std::uint64_t windows_created{0};
    std::vector<ServiceRejection> rejections{};
    // GetProcAddress lookups that failed because the real host module does not export the name
    // either (optional-API probes): not refusals, evidence only (services.dynamic_lookup_misses).
    // A lookup of a name the host module DOES export is a refusal and arrives in `rejections`.
    std::uint64_t dynamic_lookup_misses{0};
    std::vector<std::string> dynamic_lookup_miss_names{};  // first few, "<module>!<name or #ordinal>"
    // True when diagnostics records of this run were evicted before they were read, so
    // dynamic_lookup_misses is a lower bound.
    bool dynamic_lookup_misses_lower_bound{false};
    // Lists of this run that are shorter than what happened, stated next to the list as evidence: key / value
    // pairs added to G4 as they are (e.g. "services.runtime_refusals" = "70 total, 64 listed").
    std::vector<std::pair<std::string, std::string>> list_totals{};
};

// One D3D12 device observed by the bridge (G5 evidence adapter.<n>.*).
struct GraphicsDeviceFacts {
    std::string adapter_description{};
    bool software_adapter{false};
    bool debug_layer_enabled{false};
    bool info_queue_available{false};
    std::uint32_t feature_level{0};  // requested D3D_FEATURE_LEVEL
};

struct GraphicsFacts {  // G5
    bool created_through_bridge{false};
    bool debug_layer_enabled{false};
    bool device_created{false};
    std::string adapter_description{};
    std::uint32_t feature_level{0};  // D3D_FEATURE_LEVEL value
    bool command_queue_created{false};
    bool swapchain_created{false};
    bool swapchain_window_provider_owned{false};
    std::uint32_t swapchain_width{0};
    std::uint32_t swapchain_height{0};
    std::uint32_t swapchain_format{0};  // DXGI_FORMAT value
    std::uint32_t swapchain_buffer_count{0};
    std::uint32_t swapchain_swap_effect{0};  // DXGI_SWAP_EFFECT value
    std::uint64_t info_queue_error_messages{0};
    std::uint64_t info_queue_corruption_messages{0};
    std::uint64_t info_queue_warning_messages{0};
    std::uint64_t info_queue_info_messages{0};
    // Adapter policy: a device on a software adapter fails G5 ("hardware adapter required")
    // unless software_adapter_allowed. Evidence adapter.class = software | hardware.
    bool software_adapter{false};
    bool software_adapter_allowed{false};
    // Multi-device / multi-swapchain honesty (filled by the guest-run path; empty / 0 / nullopt in
    // facts that predate it, which keeps the single-device fields above authoritative):
    //  * every observed device must have the debug layer and an info queue (G5_DEBUG_LAYER_DISABLED
    //    names the adapter), and every device is listed as evidence adapter.<n>.*;
    //  * devices_created > devices.size() fails G5 (G5_DEVICE_NOT_OBSERVED);
    //  * the swapchain fields above describe swapchain `swapchain_id`; when frame_swapchain_id is
    //    set (the swapchain that produced the frame G7 judges) and differs, G5 fails
    //    (G5_SWAPCHAIN_NOT_THE_CAPTURED_ONE).
    std::vector<GraphicsDeviceFacts> devices{};
    std::uint64_t devices_created{0};
    std::uint64_t swapchains_created{0};
    std::optional<std::uint32_t> swapchain_id{};
    std::optional<std::uint32_t> frame_swapchain_id{};
    // W2B-10: the bridge found its debug-message observation removed or altered by the guest. Any
    // non-zero count fails G5 (G5_DEBUG_OBSERVATION_LOST): "clean debug layer" cannot be claimed.
    std::uint64_t info_queue_observation_lost{0};
    std::vector<std::string> info_queue_observation_loss_reasons{};
};

struct PipelineFacts {  // G6
    bool debug_layer_enabled{false};
    std::uint64_t shader_compiles_requested{0};
    std::uint64_t shader_compiles_succeeded{0};
    std::uint64_t pipeline_creation_messages{0};  // CREATE_PIPELINESTATE / CREATE_GRAPHICS... / CREATE_COMPUTE...
    std::uint64_t info_queue_error_messages{0};
    std::uint64_t info_queue_corruption_messages{0};
    // W2B-10: pipeline-state evidence from a lost debug-message observation is not evidence:
    // non-zero fails G6 (G6_DEBUG_OBSERVATION_LOST).
    std::uint64_t info_queue_observation_lost{0};
    std::vector<std::string> info_queue_observation_loss_reasons{};
};

struct FrameFacts {  // G7
    std::optional<RgbaImage> capture{};            // frame at the presentation boundary
    std::uint64_t present_index{0};
    std::int32_t present_hresult{-1};              // S_OK == 0
    bool device_removed{false};
    std::uint64_t debug_layer_error_count{0};      // ERROR + CORRUPTION messages so far
    std::optional<std::uint64_t> reported_fnv1a64{};  // value reported by the capture provider
    std::optional<RgbaImage> reference{};          // optional differential reference
    std::uint8_t per_channel_tolerance{0};
    std::string capture_png_path{};                // evidence only (set after writing the PNG)
    std::int32_t device_removed_reason{0};         // GetDeviceRemovedReason() after the present
    // Set by the guest-run path: whether on_present_completed was observed for this present.
    // When set and false G7 fails (the presentation boundary was not completed).
    std::optional<bool> present_completed{};
    // Non-empty when no selected capture was delivered: the bridge's recorded skip reason.
    std::string capture_skip_reason{};
    // Swapchain that produced the capture (capture record) and the swapchain whose Present
    // completion was observed for present_index. When both are set and differ, G7 fails
    // (G7_SWAPCHAIN_MISMATCH): the judged present is not the captured one.
    std::optional<std::uint32_t> capture_swapchain_id{};
    std::optional<std::uint32_t> present_swapchain_id{};
};

struct GuestRunObserver {
    // Single authoritative record of how the guest died. When empty and entry->fault is set,
    // entry->fault is used instead. complete_report attributes the fault to the earliest gate
    // of G3..G7 that did not pass (diagnostic GUEST_FAULT).
    std::optional<GuestFaultFacts> fault{};
    std::optional<EntryFacts> entry{};
    std::optional<ServiceFacts> services{};
    std::optional<GraphicsFacts> graphics{};
    std::optional<PipelineFacts> pipeline{};
    std::optional<FrameFacts> frame{};
    // Why graphics/pipeline/frame facts are absent although a guest ran (e.g. "not a graphics
    // application ..."); used as the NotReached summary of G5..G7 when they are absent. When set and
    // no graphics/pipeline/frame facts exist, G5..G7 do not APPLY to this guest: a fault or stranded
    // threads are then never attributed to them (W2B-12).
    std::string graphics_absent_reason{};
    // Guest threads that neither finished nor could be cancelled when the run ended (ADR-020: they
    // are never terminated). complete_report records GUEST_THREADS_STRANDED on the earliest
    // applicable gate of G3..G7 that did not pass (the rule used for faults), or after the last
    // (applicable) gate when all passed,
    // and copies the values into the report. exit_reason names how the run ended (e.g. "Timeout").
    std::size_t stranded_threads{0};
    bool providers_leaked{false};
    std::string exit_reason{};
};

// ---------------------------------------------------------------------------------------
// Evaluators
// ---------------------------------------------------------------------------------------

class AppCompatGate {
public:
    // G1: authorized executable validation. `manifest` defaults to default_manifest_path(exe).
    [[nodiscard]] static G1Output evaluate_g1(
        const std::filesystem::path& exe,
        const std::optional<std::filesystem::path>& manifest = std::nullopt);

    // The file and PE checks of G1 alone, with no authorization of any kind: readable, within the size limit, not a
    // packaged container, a supported native PE32+ AMD64 executable (not CLR, no writable+executable section, not a DLL).
    // Shared by G1, evaluate_g1_pinned and the inspect mode; Passed exactly when no check failed. `image` is set whenever
    // the file parsed, with the very bytes that were hashed.
    [[nodiscard]] static G1Output evaluate_image_file(const std::filesystem::path& exe);

    // The production run's counterpart of G1 (no authorization manifest exists in this path): the checks of
    // evaluate_image_file plus "the sha256 of the bytes read equals `expected_sha256`" (compared case-insensitively;
    // G1_PINNED_DIGEST_MISMATCH otherwise, G1_PINNED_DIGEST_INVALID when it is not 64 hex digits). Its evidence says
    // authorization.source = pinned digest (--expect-sha256), and its summaries do not claim a manifest.
    [[nodiscard]] static G1Output evaluate_g1_pinned(const std::filesystem::path& exe, std::string_view expected_sha256);

    // G2: resolve every normal and delay import of `image` against `registry`. A null registry
    // is allowed only together with a classifier (resolution is then decided by the classifier:
    // resolved == classified as Interposed or HostForwarded).
    [[nodiscard]] static GateResult evaluate_g2(
        const exec::ParsedPeImage& image,
        const exec::HostImportRegistry* registry,
        const ImportClassifier& classifier = {},
        const G2Options& options = {});

    // G2 from a real import ledger joined with the image (abi::GuestProcess::resolve_imports()).
    // Fails on any Rejected or unresolved import (G2_REJECTED_IMPORT / G2_UNRESOLVED_IMPORT: a
    // Rejected row recorded by the resolution fallback provider "pz_abi" = no provider binds it),
    // any import without a ledger record (G2_UNCLASSIFIED), disposition_conflicts != 0
    // (G2_DISPOSITION_CONFLICTS), and when `validated_sha256` (G1) and `resolved_sha256` (the bytes
    // that were resolved) are both non-empty and differ (G2_IMAGE_CHANGED).
    [[nodiscard]] static GateResult evaluate_g2_ledger(
        const abi::ImageImportReport& imports,
        std::size_t disposition_conflicts,
        std::string_view validated_sha256 = {},
        std::string_view resolved_sha256 = {},
        const G2Options& options = {});

    // G3-G7: pure evaluators. Absent facts yield NotReached (never Passed).
    [[nodiscard]] static GateResult evaluate_g3(const std::optional<EntryFacts>& facts);
    [[nodiscard]] static GateResult evaluate_g4(const std::optional<ServiceFacts>& facts);
    [[nodiscard]] static GateResult evaluate_g5(const std::optional<GraphicsFacts>& facts);
    [[nodiscard]] static GateResult evaluate_g6(const std::optional<PipelineFacts>& facts);
    [[nodiscard]] static GateResult evaluate_g7(const std::optional<FrameFacts>& facts);

    // Records G3-G7 from `observer` (nullptr: all NotReached "no guest run observed") and
    // G8-G10 as NotReached ("not part of M11-A"), then stamps finished_utc. A gate of G3..G7
    // without facts is NotReached "blocked by <gate>: <state>" when an earlier gate did not pass
    // (never "no guest run observed"). Every observed fault is kept in report.guest_fault, even
    // when no gate could record it.
    static void complete_report(AppGateReport& report, const GuestRunObserver* observer);

    // True when the image imports CreateWindowExW/CreateWindowExA (hint for ServiceFacts).
    [[nodiscard]] static bool image_creates_windows(const exec::ParsedPeImage& image) noexcept;
};

// ---------------------------------------------------------------------------------------
// Report writers
// ---------------------------------------------------------------------------------------

[[nodiscard]] std::string report_to_json(const AppGateReport& report);
[[nodiscard]] core::Status write_report_json(
    const std::filesystem::path& path, const AppGateReport& report) noexcept;

}  // namespace pz::app
