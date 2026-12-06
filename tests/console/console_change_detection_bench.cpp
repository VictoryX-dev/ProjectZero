// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-063 console integration: a measurement, not a test of behaviour. What it costs to find out, at every
// submission, whether the title changed the memory of the textures it fills (console_resources.cpp
// upload_title_textures), with about 256 MiB of such textures: the runtime's way (every texture's memory
// hashed whole, pz::graphics::console_texture::contents_hash, after a VirtualQuery of its range) against
// write watching (MEM_WRITE_WATCH, GetWriteWatch with reset) and page guards (PAGE_GUARD, a vectored handler
// marking the page, the pages re-armed with VirtualProtect at each submission; the arming counted).
//
// Runs only when asked for: PZ_CONSOLE_BENCH=1 in the environment (else skipped). Writes its numbers to
// console_change_detection_bench.txt in the build directory and to the test output. Scenarios:
//   a. no writes between submissions;
//   b. between submissions the title writes 4096 scattered pages (one byte each) and rewrites one texture
//      whole (16 MiB);
//   c. two threads submit at once, 4 ms apart (detection serialized as the runtime's upload lock does), while
//      a third writes 256 scattered pages every millisecond.
// Only detection is timed: what a submission does with a changed texture (detile, upload) is the same for
// every way. The page-guard variant here does not close its race (a write between taking a page's mark and
// re-arming it is missed); it measures cost only.

#include "pz/graphics/console_texture_layout.hpp"

#include <gtest/gtest.h>

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <random>
#include <span>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

constexpr std::size_t kTextures = 16u;
constexpr std::size_t kTextureBytes = 16u << 20;  // 16 x 16 MiB = 256 MiB
constexpr std::size_t kPage = 4096u;
constexpr std::size_t kPages = kTextureBytes / kPage;
constexpr int kSubmissions = 24;
constexpr std::size_t kScattered = 4096u;

double ms_since(Clock::time_point t) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
}

enum class Way { kHash, kWriteWatch, kGuard };
const char* name_of(Way w) {
    return w == Way::kHash ? "hash" : w == Way::kWriteWatch ? "write watch" : "page guard";
}

// The page-guard variant's marks, found by the vectored handler.
struct Guarded {
    std::uint8_t* base;
    std::unique_ptr<std::atomic<std::uint64_t>[]> marks;  // one bit a page
};
std::vector<Guarded>* g_guarded = nullptr;
std::atomic<std::uint64_t> g_faults{0};

LONG CALLBACK on_guard(EXCEPTION_POINTERS* e) {
    if (e->ExceptionRecord->ExceptionCode != STATUS_GUARD_PAGE_VIOLATION || g_guarded == nullptr ||
        e->ExceptionRecord->NumberParameters < 2u) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const auto at = static_cast<std::uintptr_t>(e->ExceptionRecord->ExceptionInformation[1]);
    for (auto& g : *g_guarded) {
        const auto b = reinterpret_cast<std::uintptr_t>(g.base);
        if (at >= b && at < b + kTextureBytes) {
            const std::size_t page = (at - b) / kPage;
            g.marks[page / 64u].fetch_or(1ull << (page % 64u), std::memory_order_relaxed);
            g_faults.fetch_add(1u, std::memory_order_relaxed);
            return EXCEPTION_CONTINUE_EXECUTION;  // the guard is gone from that page
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

class Textures {
public:
    explicit Textures(Way way) : way_(way) {
        const DWORD kind = MEM_RESERVE | MEM_COMMIT | (way == Way::kWriteWatch ? MEM_WRITE_WATCH : 0u);
        for (std::size_t i = 0; i < kTextures; ++i) {
            auto* p = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, kTextureBytes, kind, PAGE_READWRITE));
            if (p == nullptr) {
                return;
            }
            std::memset(p, static_cast<int>(i), kTextureBytes);
            base_.push_back(p);
            hashes_.push_back(0u);
        }
        if (way == Way::kWriteWatch) {
            for (auto* p : base_) {
                ResetWriteWatch(p, kTextureBytes);
            }
        }
        if (way == Way::kGuard) {
            for (auto* p : base_) {
                guarded_.push_back(Guarded{p, std::make_unique<std::atomic<std::uint64_t>[]>(kPages / 64u)});
            }
            g_guarded = &guarded_;
            handler_ = AddVectoredExceptionHandler(1u, &on_guard);
            const auto t = Clock::now();
            for (auto* p : base_) {
                DWORD old = 0;
                VirtualProtect(p, kTextureBytes, PAGE_READWRITE | PAGE_GUARD, &old);
            }
            arm_ms_ = ms_since(t);
        }
    }
    ~Textures() {
        if (handler_ != nullptr) {
            RemoveVectoredExceptionHandler(handler_);
            g_guarded = nullptr;
        }
        for (auto* p : base_) {
            VirtualFree(p, 0u, MEM_RELEASE);
        }
    }
    Textures(const Textures&) = delete;
    Textures& operator=(const Textures&) = delete;

    [[nodiscard]] bool made() const { return base_.size() == kTextures; }
    [[nodiscard]] double arm_ms() const { return arm_ms_; }

    // One submission's detection: the textures found changed.
    std::size_t detect() {
        std::size_t changed = 0;
        for (std::size_t i = 0; i < kTextures; ++i) {
            std::uint8_t* const p = base_[i];
            switch (way_) {
            case Way::kHash: {
                MEMORY_BASIC_INFORMATION mbi{};
                if (VirtualQuery(p, &mbi, sizeof(mbi)) == 0u || mbi.State != MEM_COMMIT) {
                    continue;
                }
                const auto h = pz::graphics::console_texture::contents_hash(std::span<const std::uint8_t>{p, kTextureBytes});
                changed += h != hashes_[i] ? 1u : 0u;
                hashes_[i] = h;
                break;
            }
            case Way::kWriteWatch: {
                ULONG_PTR count = kPages;
                ULONG granularity = 0;
                if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, p, kTextureBytes, written_.data(), &count, &granularity) == 0u) {
                    changed += count != 0u ? 1u : 0u;
                }
                break;
            }
            case Way::kGuard: {
                bool any = false;
                Guarded& g = guarded_[i];
                for (std::size_t w = 0; w < kPages / 64u; ++w) {
                    std::uint64_t bits = g.marks[w].exchange(0u, std::memory_order_relaxed);
                    any = any || bits != 0u;
                    while (bits != 0u) {  // re-arm each run of marked pages
                        const auto first = static_cast<std::size_t>(std::countr_zero(bits));
                        const auto run = static_cast<std::size_t>(std::countr_one(bits >> first));
                        DWORD old = 0;
                        VirtualProtect(p + (w * 64u + first) * kPage, run * kPage, PAGE_READWRITE | PAGE_GUARD, &old);
                        ++protect_calls_;
                        bits = run + first >= 64u ? 0u : bits & ~(((1ull << run) - 1u) << first);
                    }
                }
                changed += any ? 1u : 0u;
                break;
            }
            }
        }
        return changed;
    }

    // Writes one byte in each of `count` pages chosen at random.
    void scatter(std::mt19937& rng, std::size_t count) {
        std::uniform_int_distribution<std::size_t> texture(0u, kTextures - 1u);
        std::uniform_int_distribution<std::size_t> page(0u, kPages - 1u);
        for (std::size_t i = 0; i < count; ++i) {
            base_[texture(rng)][page(rng) * kPage + 17u] ^= 0x5au;
        }
    }
    void rewrite(std::size_t index, int value) {
        std::memset(base_[index % kTextures], value, kTextureBytes);
    }
    [[nodiscard]] std::uint64_t protect_calls() const { return protect_calls_; }

private:
    Way way_;
    std::vector<std::uint8_t*> base_;
    std::vector<std::uint64_t> hashes_;
    std::vector<Guarded> guarded_;
    std::vector<void*> written_ = std::vector<void*>(kPages);
    void* handler_{nullptr};
    double arm_ms_{0.0};
    std::uint64_t protect_calls_{0};
};

struct Row {
    double detect_ms{0.0};  // per submission
    double max_ms{0.0};     // the longest submission (stalls)
    double write_ms{0.0};   // the title's writes per frame (b) or in all (c)
    std::uint64_t pages{0}; // pages written per frame (b) or in all (c)
};

Row single(Way way, bool writes, double* arm) {
    Textures t{way};
    Row r;
    if (!t.made()) {
        return r;
    }
    *arm = t.arm_ms();
    std::mt19937 rng{7u};
    (void)t.detect();  // the first submission takes every texture as changed
    double total = 0.0;
    double write_total = 0.0;
    for (int s = 0; s < kSubmissions; ++s) {
        if (writes) {
            const auto w = Clock::now();
            t.scatter(rng, kScattered);
            t.rewrite(static_cast<std::size_t>(s), s);
            write_total += ms_since(w);
        }
        const auto d = Clock::now();
        (void)t.detect();
        const double ms = ms_since(d);
        total += ms;
        r.max_ms = std::max(r.max_ms, ms);
    }
    r.detect_ms = total / kSubmissions;
    r.write_ms = write_total / kSubmissions;
    r.pages = writes ? kScattered + kPages : 0u;
    return r;
}

Row concurrent(Way way) {
    Textures t{way};
    Row r;
    if (!t.made()) {
        return r;
    }
    (void)t.detect();
    std::mutex upload;  // the runtime's upload_mu
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> pages{0};
    double write_ms = 0.0;
    std::thread writer{[&] {
        std::mt19937 rng{11u};
        const auto w = Clock::now();
        while (!stop.load(std::memory_order_relaxed)) {
            t.scatter(rng, 256u);
            pages.fetch_add(256u, std::memory_order_relaxed);
            std::this_thread::sleep_for(std::chrono::milliseconds{1});  // about 4000 pages a 16 ms frame
        }
        write_ms = ms_since(w);
    }};
    double totals[2] = {0.0, 0.0};
    double maxes[2] = {0.0, 0.0};
    auto submit = [&](int k) {
        for (int s = 0; s < kSubmissions; ++s) {
            const auto d = Clock::now();
            {
                std::lock_guard lk{upload};
                (void)t.detect();
            }
            const double ms = ms_since(d);
            totals[k] += ms;
            maxes[k] = std::max(maxes[k], ms);
            std::this_thread::sleep_for(std::chrono::milliseconds{4});  // the title's frame work
        }
    };
    std::thread a{submit, 0};
    std::thread b{submit, 1};
    a.join();
    b.join();
    stop.store(true);
    writer.join();
    r.detect_ms = (totals[0] + totals[1]) / (2.0 * kSubmissions);
    r.max_ms = std::max(maxes[0], maxes[1]);
    r.write_ms = write_ms;
    r.pages = pages.load();
    return r;
}

TEST(ConsoleBench, TitleTextureChangeDetection) {
    char on[4] = {};
    if (GetEnvironmentVariableA("PZ_CONSOLE_BENCH", on, sizeof on) != 1u || on[0] != '1') {
        GTEST_SKIP() << "a measurement: runs with PZ_CONSOLE_BENCH=1";
    }
    std::ostringstream out;
    out << "title texture change detection, " << kTextures << " x " << (kTextureBytes >> 20) << " MiB, "
        << kSubmissions << " submissions\n";
    // The plain writes' cost, to tell what a way adds to each written page.
    double plain_ms = 0.0;
    {
        double arm = 0.0;
        plain_ms = single(Way::kHash, true, &arm).write_ms;
    }
    for (Way way : {Way::kHash, Way::kWriteWatch, Way::kGuard}) {
        double arm = 0.0;
        g_faults.store(0u);
        const Row a = single(way, false, &arm);
        const Row b = single(way, true, &arm);
        const std::uint64_t faults_b = g_faults.load();
        g_faults.store(0u);
        const Row c = concurrent(way);
        const double per_page_us = b.pages != 0u ? (b.write_ms - plain_ms) * 1000.0 / static_cast<double>(b.pages) : 0.0;
        char line[512];
        std::snprintf(line, sizeof line,
                      "%-11s a: %8.3f ms/submission (max %8.3f) | b: %8.3f ms/submission (max %8.3f), writes %8.3f "
                      "ms/frame for %llu pages, +%.3f us/written page | c: %8.3f ms/submission, max %8.3f, "
                      "writer %llu pages in %.0f ms | arming %.3f ms, faults in b %llu\n",
                      name_of(way), a.detect_ms, a.max_ms, b.detect_ms, b.max_ms, b.write_ms,
                      static_cast<unsigned long long>(b.pages), per_page_us, c.detect_ms, c.max_ms,
                      static_cast<unsigned long long>(c.pages), c.write_ms, arm,
                      static_cast<unsigned long long>(faults_b));
        out << line;
        EXPECT_GT(a.detect_ms + b.detect_ms, 0.0) << name_of(way) << ": the textures were not made";
    }
    std::printf("%s", out.str().c_str());
    std::ofstream{std::string{PZ_CONSOLE_FRAME_PNG_DIR} + "/console_change_detection_bench.txt"} << out.str();
}

}  // namespace
