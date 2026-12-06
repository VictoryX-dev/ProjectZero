// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Shared fixtures for pz_m11_desktop_tests: a GuestProcessServices test double with a private
// sandbox directory, a recording import ledger, a frame-capture collector and an import resolver.

#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "pz/abi/abi_provider.hpp"
#include "pz/abi/frame_capture.hpp"
#include "pz/exec/host_imports.hpp"
#include "pz/kernel/filesystem.hpp"

namespace pz::abi::test {

// Guest package root as the guest sees it: absolute guest paths must start with this prefix.
inline constexpr std::wstring_view kGuestRoot = L"G:\\pkg\\";

class TestProcess final : public GuestProcessServices {
public:
    // Creates a fresh sandbox directory under %TEMP%.
    static std::unique_ptr<TestProcess> create(WindowMode mode = WindowMode::Headless);
    ~TestProcess() override;

    TestProcess(const TestProcess&) = delete;
    TestProcess& operator=(const TestProcess&) = delete;

    [[nodiscard]] core::Result<std::filesystem::path> resolve_guest_read_path(
        std::wstring_view guest_path) const noexcept override;
    [[nodiscard]] kernel::SandboxedFileSystem* asset_filesystem() noexcept override { return fs_.get(); }
    [[nodiscard]] void* exit_requested_event() const noexcept override { return exit_event_; }
    [[nodiscard]] std::uintptr_t guest_image_base() const noexcept override { return image_base_; }
    [[nodiscard]] WindowMode window_mode() const noexcept override { return mode_; }

    void set_image_base(std::uintptr_t base) noexcept { image_base_ = base; }
    void request_exit() noexcept { SetEvent(exit_event_); }
    void clear_exit() noexcept { ResetEvent(exit_event_); }

    [[nodiscard]] const std::filesystem::path& root() const noexcept { return root_; }
    // Writes `content` to `relative` (generic separators) under the sandbox root.
    void write_file(std::string_view relative, std::string_view content) const;
    [[nodiscard]] std::uint64_t refusals() const noexcept { return refusals_; }

private:
    TestProcess() = default;

    std::filesystem::path root_{};
    std::unique_ptr<kernel::SandboxedFileSystem> fs_{};
    HANDLE exit_event_{nullptr};
    std::uintptr_t image_base_{0};
    WindowMode mode_{WindowMode::Headless};
    mutable std::uint64_t refusals_{0};
};

struct LedgerEntry {
    std::string provider{};
    std::string module{};
    std::string symbol{};
    std::uint16_t ordinal{0};
    bool by_ordinal{false};
    ImportDisposition disposition{ImportDisposition::Rejected};
};

class TestLedger final : public ImportLedgerSink {
public:
    void record(const ImportRecord& rec) noexcept override;

    [[nodiscard]] std::vector<LedgerEntry> entries() const;
    [[nodiscard]] std::size_t count(std::string_view module, ImportDisposition d) const;
    // Disposition of a named symbol, or nullptr when not recorded.
    [[nodiscard]] const LedgerEntry* find(std::string_view module, std::string_view symbol) const;
    [[nodiscard]] const LedgerEntry* find_ordinal(std::string_view module, std::uint16_t ordinal) const;
    void clear();

private:
    mutable std::mutex mu_{};
    std::vector<LedgerEntry> entries_{};
};

struct PresentCompletion {
    std::uint64_t present_index{0};
    std::uint32_t swapchain_id{0};
    std::int32_t present_hresult{0};
    std::int32_t device_removed_reason{0};
    std::size_t captures_before{0};  // Captures delivered before this completion was reported.
    DWORD thread_id{0};
};

class CaptureCollector final : public FrameCaptureSink {
public:
    void on_frame_captured(const FrameCapture& capture) noexcept override;
    void on_present_completed(std::uint64_t present_index, std::uint32_t swapchain_id, std::int32_t present_hresult,
                              std::int32_t device_removed_reason) noexcept override;
    [[nodiscard]] std::vector<FrameCapture> captures() const;
    [[nodiscard]] std::vector<PresentCompletion> completions() const;
    void clear();

private:
    mutable std::mutex mu_{};
    std::vector<FrameCapture> captures_{};
    std::vector<PresentCompletion> completions_{};
};

// Resolves a registered import as a typed host function pointer (nullptr when absent).
template <typename Fn>
[[nodiscard]] Fn import_fn(const exec::HostImportRegistry& reg, std::string_view module, std::string_view symbol) {
    auto r = reg.resolve(module, symbol);
    return r.has_value() ? reinterpret_cast<Fn>(static_cast<std::uintptr_t>(r->value())) : nullptr;
}

// Pumps host messages for this thread without dispatching to anything but host procedures.
void drain_thread_messages() noexcept;

// --- ADR-055 guest exit path for tests ------------------------------------------------------------
// kernel::GuestThreadManager::exit_current_thread (and GuestProcess) are not available on this
// branch, so the tests reproduce the same mechanism: the host base frame of a dedicated thread
// captures its context once (RtlCaptureContext) and exit_guest_thread() restores it
// (RtlRestoreContext without an exception record). Every frame above the anchor - guest window
// procedures, provider frames, USER32 callback frames - is abandoned without unwinding: no
// destructor, __finally block or exception filter runs. This is neither a C++ exception nor a
// normal return.
struct AnchoredExit {
    bool exited{false};  // Ended through exit_guest_thread() (otherwise the body returned).
    std::uint64_t exit_code{0};
    DWORD thread_id{0};
};

class AnchoredGuestThread {
public:
    using Body = void (*)(void* arg);
    // Runs on the guest thread, from its base frame, after the body returned or exited (the
    // equivalent of GuestThreadHooks::on_finish).
    using Finish = void (*)(void* arg, const AnchoredExit& how);

    AnchoredGuestThread(Body body, void* arg, Finish finish = nullptr);
    ~AnchoredGuestThread();  // Joins.
    AnchoredGuestThread(const AnchoredGuestThread&) = delete;
    AnchoredGuestThread& operator=(const AnchoredGuestThread&) = delete;

    AnchoredExit join();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Ends the calling anchored guest thread (ExitThread / the last step of ExitProcess).
[[noreturn]] void exit_guest_thread(std::uint64_t code) noexcept;

// RGBA8 pixel accessor for a FrameCapture.
struct Rgba {
    std::uint8_t r, g, b, a;
};
[[nodiscard]] Rgba pixel(const FrameCapture& cap, std::uint32_t x, std::uint32_t y) noexcept;

}  // namespace pz::abi::test
