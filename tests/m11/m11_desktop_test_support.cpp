// SPDX-License-Identifier: GPL-3.0-or-later
#include "m11_desktop_test_support.hpp"

#include <atomic>
#include <cstdlib>
#include <fstream>
#include <system_error>
#include <thread>

#if defined(__SANITIZE_ADDRESS__)
#include <sanitizer/asan_interface.h>
#endif

namespace pz::abi::test {

namespace {

std::atomic<std::uint32_t> g_sandbox_counter{0};

// --- ADR-055 exit anchor (mirrors src/kernel/guest_thread.cpp on the integration branch) ------
struct alignas(16) ExitAnchor {
    CONTEXT context;
    volatile LONG taken;
    std::uint64_t exit_code;
    bool exited;
};

thread_local ExitAnchor* t_exit_anchor = nullptr;

// POD-only frame. After RtlCaptureContext returns the second time (resumed by
// exit_guest_thread), only memory reached through the thread-local anchor pointer is read.
__declspec(noinline) void run_anchored_pod(AnchoredGuestThread::Body body, void* arg, ExitAnchor* anchor) noexcept {
    anchor->taken = 0;
    anchor->exit_code = 0;
    anchor->exited = false;
    t_exit_anchor = anchor;
    RtlCaptureContext(&t_exit_anchor->context);
    ExitAnchor* const resumed = t_exit_anchor;
    if (resumed != nullptr && resumed->taken != 0) {
        resumed->exited = true;
        t_exit_anchor = nullptr;
        return;
    }
    body(arg);
    t_exit_anchor = nullptr;
}

[[nodiscard]] bool is_sep(wchar_t c) noexcept { return c == L'\\' || c == L'/'; }

[[nodiscard]] bool istarts_with(std::wstring_view s, std::wstring_view prefix) noexcept {
    if (s.size() < prefix.size()) {
        return false;
    }
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        wchar_t a = s[i];
        wchar_t b = prefix[i];
        if (is_sep(a) && is_sep(b)) {
            continue;
        }
        if (a >= L'A' && a <= L'Z') a = static_cast<wchar_t>(a - L'A' + L'a');
        if (b >= L'A' && b <= L'Z') b = static_cast<wchar_t>(b - L'A' + L'a');
        if (a != b) {
            return false;
        }
    }
    return true;
}

}  // namespace

std::unique_ptr<TestProcess> TestProcess::create(WindowMode mode) {
    std::unique_ptr<TestProcess> p(new TestProcess());
    p->mode_ = mode;
    p->image_base_ = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    const auto id = g_sandbox_counter.fetch_add(1u);
    p->root_ = std::filesystem::temp_directory_path() /
               (L"pz_m11_desktop_" + std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(id));
    std::error_code ec;
    std::filesystem::remove_all(p->root_, ec);
    std::filesystem::create_directories(p->root_, ec);
    auto fs = kernel::SandboxedFileSystem::create(p->root_);
    if (fs.has_value()) {
        p->fs_ = std::move(*fs);
    }
    p->exit_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    return p;
}

TestProcess::~TestProcess() {
    fs_.reset();
    if (exit_event_ != nullptr) {
        CloseHandle(exit_event_);
    }
    std::error_code ec;
    std::filesystem::remove_all(root_, ec);
}

core::Result<std::filesystem::path> TestProcess::resolve_guest_read_path(std::wstring_view guest_path) const noexcept {
    try {
        std::wstring_view rel = guest_path;
        if (istarts_with(rel, kGuestRoot)) {
            rel.remove_prefix(kGuestRoot.size());
        } else if ((!rel.empty() && is_sep(rel.front())) || (rel.size() >= 2u && rel[1] == L':')) {
            ++refusals_;
            return std::unexpected(
                core::Error::make(core::ErrorCategory::PermissionDenied, "test: path outside guest package root"));
        }
        std::vector<std::wstring> parts;
        std::size_t start = 0;
        while (start <= rel.size()) {
            std::size_t end = start;
            while (end < rel.size() && !is_sep(rel[end])) {
                ++end;
            }
            const std::wstring comp(rel.substr(start, end - start));
            if (comp == L"..") {
                if (parts.empty()) {
                    ++refusals_;
                    return std::unexpected(
                        core::Error::make(core::ErrorCategory::PermissionDenied, "test: path escapes package root"));
                }
                parts.pop_back();
            } else if (!comp.empty() && comp != L".") {
                if (comp.find(L':') != std::wstring::npos) {
                    ++refusals_;
                    return std::unexpected(
                        core::Error::make(core::ErrorCategory::PermissionDenied, "test: stream syntax refused"));
                }
                parts.push_back(comp);
            }
            start = end + 1u;
        }
        if (parts.empty()) {
            return std::unexpected(core::Error::make(core::ErrorCategory::InvalidArgument, "test: empty path"));
        }
        std::filesystem::path out;
        for (const auto& c : parts) {
            out /= c;
        }
        return out;
    } catch (...) {
        return std::unexpected(core::Error::make(core::ErrorCategory::OutOfMemory, "test: allocation failed"));
    }
}

void TestProcess::write_file(std::string_view relative, std::string_view content) const {
    const std::filesystem::path p = root_ / std::filesystem::path(std::u8string(relative.begin(), relative.end()));
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

void TestLedger::record(const ImportRecord& rec) noexcept {
    try {
        std::lock_guard lk(mu_);
        entries_.push_back(LedgerEntry{std::string(rec.provider), std::string(rec.module_name),
                                       std::string(rec.symbol_name), rec.ordinal, rec.by_ordinal, rec.disposition});
    } catch (...) {
    }
}

std::vector<LedgerEntry> TestLedger::entries() const {
    std::lock_guard lk(mu_);
    return entries_;
}

namespace {
[[nodiscard]] bool iequal(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        char x = a[i];
        char y = b[i];
        if (x >= 'A' && x <= 'Z') x = static_cast<char>(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = static_cast<char>(y - 'A' + 'a');
        if (x != y) {
            return false;
        }
    }
    return true;
}
}  // namespace

std::size_t TestLedger::count(std::string_view module, ImportDisposition d) const {
    std::lock_guard lk(mu_);
    std::size_t n = 0;
    for (const auto& e : entries_) {
        if (iequal(e.module, module) && e.disposition == d && !e.by_ordinal) {
            ++n;
        }
    }
    return n;
}

const LedgerEntry* TestLedger::find(std::string_view module, std::string_view symbol) const {
    std::lock_guard lk(mu_);
    for (const auto& e : entries_) {
        if (iequal(e.module, module) && e.symbol == symbol && !e.by_ordinal) {
            return &e;
        }
    }
    return nullptr;
}

const LedgerEntry* TestLedger::find_ordinal(std::string_view module, std::uint16_t ordinal) const {
    std::lock_guard lk(mu_);
    for (const auto& e : entries_) {
        if (iequal(e.module, module) && e.by_ordinal && e.ordinal == ordinal) {
            return &e;
        }
    }
    return nullptr;
}

void TestLedger::clear() {
    std::lock_guard lk(mu_);
    entries_.clear();
}

void CaptureCollector::on_frame_captured(const FrameCapture& capture) noexcept {
    try {
        std::lock_guard lk(mu_);
        captures_.push_back(capture);
    } catch (...) {
    }
}

void CaptureCollector::on_present_completed(std::uint64_t present_index, std::uint32_t swapchain_id,
                                            std::int32_t present_hresult, std::int32_t device_removed_reason) noexcept {
    try {
        std::lock_guard lk(mu_);
        completions_.push_back(PresentCompletion{present_index, swapchain_id, present_hresult, device_removed_reason,
                                                 captures_.size(), GetCurrentThreadId()});
    } catch (...) {
    }
}

std::vector<FrameCapture> CaptureCollector::captures() const {
    std::lock_guard lk(mu_);
    return captures_;
}

std::vector<PresentCompletion> CaptureCollector::completions() const {
    std::lock_guard lk(mu_);
    return completions_;
}

void CaptureCollector::clear() {
    std::lock_guard lk(mu_);
    captures_.clear();
    completions_.clear();
}

void drain_thread_messages() noexcept {
    MSG msg{};
    while (PeekMessageW(&msg, nullptr, 0u, 0u, PM_REMOVE) != FALSE) {
        if (msg.message == WM_QUIT) {
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

struct AnchoredGuestThread::Impl {
    std::thread thread{};
    AnchoredExit result{};
    bool joined{false};
};

AnchoredGuestThread::AnchoredGuestThread(Body body, void* arg, Finish finish) : impl_(std::make_unique<Impl>()) {
    Impl* const impl = impl_.get();
    impl->thread = std::thread([impl, body, arg, finish] {
        ExitAnchor anchor{};
        run_anchored_pod(body, arg, &anchor);
        AnchoredExit how{};
        how.exited = anchor.exited;
        how.exit_code = anchor.exit_code;
        how.thread_id = GetCurrentThreadId();
        if (finish != nullptr) {
            finish(arg, how);
        }
        impl->result = how;
    });
}

AnchoredGuestThread::~AnchoredGuestThread() {
    (void)join();
}

AnchoredExit AnchoredGuestThread::join() {
    if (!impl_->joined && impl_->thread.joinable()) {
        impl_->thread.join();
        impl_->joined = true;
    }
    return impl_->result;
}

void exit_guest_thread(std::uint64_t code) noexcept {
    ExitAnchor* const anchor = t_exit_anchor;
    if (anchor == nullptr) {
        std::abort();  // Not on an anchored guest thread: a test bug.
    }
#if defined(__SANITIZE_ADDRESS__)
    // The abandoned frames never run their epilogues: clear their stack poisoning.
    __asan_handle_no_return();
#endif
    anchor->exit_code = code;
    anchor->taken = 1;
    RtlRestoreContext(&anchor->context, nullptr);
    std::abort();  // Unreachable: RtlRestoreContext does not return.
}

Rgba pixel(const FrameCapture& cap, std::uint32_t x, std::uint32_t y) noexcept {
    const std::size_t off = (static_cast<std::size_t>(y) * cap.width + x) * 4u;
    if (off + 4u > cap.rgba8.size()) {
        return Rgba{0, 0, 0, 0};
    }
    return Rgba{cap.rgba8[off], cap.rgba8[off + 1u], cap.rgba8[off + 2u], cap.rgba8[off + 3u]};
}

}  // namespace pz::abi::test
