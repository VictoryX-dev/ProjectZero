// SPDX-License-Identifier: GPL-3.0-or-later
// Targeted tests of the title-texture coherency component (console_coherency.hpp): plain committed memory (and
// section views for physical-page aliases) as the title's memory, a fake GPU whose transfers copy bytes and whose
// fences are counters. Real no-access faults go through the component's vectored handler.
// ConsoleProtectionCost.Measure is a measurement, not a check: it runs only when named.

#include <gtest/gtest.h>

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "console_coherency.hpp"
#include "console_memory_gate.hpp"

namespace {

using namespace pz::abi::console_gpu;
using pz::memory::CompletionDomainType;
using pz::memory::ResourceOwnership;

constexpr std::size_t kPage = 4096;

std::uint64_t fnv(std::span<const std::uint8_t> bytes) {
    std::uint64_t h = 1469598103934665603ull;
    for (const std::uint8_t b : bytes) {
        h = (h ^ b) * 1099511628211ull;
    }
    return h;
}

std::uint8_t peek(const std::uint8_t* p) {
    return *static_cast<const volatile std::uint8_t*>(p);
}

void poke(std::uint8_t* p, std::uint8_t v) {
    *static_cast<volatile std::uint8_t*>(p) = v;
}

DWORD protection_of(const void* p) {
    MEMORY_BASIC_INFORMATION mbi{};
    VirtualQuery(p, &mbi, sizeof mbi);
    return mbi.Protect;
}

struct Mem {
    explicit Mem(std::size_t n, DWORD extra = 0) : size(n) {
        p = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, n, MEM_RESERVE | MEM_COMMIT | extra, PAGE_READWRITE));
        if (p != nullptr) {
            std::memset(p, 0x11, n);
        }
    }
    ~Mem() {
        if (p != nullptr) {
            VirtualFree(p, 0, MEM_RELEASE);
        }
    }
    Mem(const Mem&) = delete;
    Mem& operator=(const Mem&) = delete;
    std::uint8_t* p{nullptr};
    std::size_t size{0};
};

struct FakeTexture {
    std::vector<std::uint8_t> bytes;  // the host texture, in the memory's layout
    std::vector<CoherencySubresource> subs;
};

// The host GPU: uploads copy memory into the host texture and complete at once; readbacks copy it back; a
// queue's fence completes when a test says so or when the CPU waits for it.
struct FakeGpu {
    std::mutex mu;
    std::array<std::atomic<std::uint64_t>, 8> completed{};
    std::vector<std::pair<CoherencyQueue, std::uint64_t>> waits;
    std::uint64_t upload_value{0};
    CoherencyQueue upload_queue{0};
    int wait_sleep_ms{0};
    int readbacks{0};
    std::function<void()> on_readback;
    // While true, a wait finds the queue stalled behind a CPU-signalled wait (nothing completes).
    std::atomic<bool> stalled{false};
    int stalled_waits{0};

    CoherencyTransfers transfers() {
        CoherencyTransfers t;
        t.completed_fence = [this](CoherencyQueue q) { return completed[q].load(); };
        t.wait_fence = [this](CoherencyQueue q, std::uint64_t v) {
            if (wait_sleep_ms != 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(wait_sleep_ms));
            }
            std::lock_guard lk{mu};
            if (stalled.load()) {
                ++stalled_waits;
                return FenceWait::Stalled;
            }
            waits.emplace_back(q, v);
            std::uint64_t cur = completed[q].load();
            while (cur < v && !completed[q].compare_exchange_weak(cur, v)) {
            }
            return FenceWait::Reached;
        };
        t.upload = [this](std::span<const UploadRequest> requests) {
            std::lock_guard lk{mu};
            for (const UploadRequest& r : requests) {
                auto* tex = static_cast<FakeTexture*>(r.host);
                const CoherencySubresource& s = tex->subs[r.subresource];
                std::memcpy(tex->bytes.data() + s.offset, r.texture_memory.data() + s.offset, s.size);
            }
            ++upload_value;
            completed[upload_queue].store(upload_value);
            return upload_value;
        };
        t.readback = [this](void* host, std::uint32_t /*sub*/, std::uint64_t offset, std::span<std::uint8_t> range) {
            if (on_readback) {
                on_readback();
            }
            std::lock_guard lk{mu};
            auto* tex = static_cast<FakeTexture*>(host);
            std::memcpy(range.data(), tex->bytes.data() + offset, range.size());
            ++readbacks;
            return true;
        };
        return t;
    }

    void write(FakeTexture& t, std::uint32_t sub, std::uint8_t value) {
        std::lock_guard lk{mu};
        std::memset(t.bytes.data() + t.subs[sub].offset, value, t.subs[sub].size);
    }
};

std::unique_ptr<CpuChangeSource> hash_source() {
    return make_change_source([](std::span<const std::uint8_t> b) { return fnv(b); });
}

struct Rig {
    explicit Rig(std::unique_ptr<CpuChangeSource> changes = hash_source(),
                 BackingResolver resolver = private_memory_resolver()) {
        coh = std::make_unique<ConsoleCoherency>(gpu.transfers(), std::move(changes), std::move(resolver));
        upload = coh->register_queue(CompletionDomainType::CopyQueue);
        coh->set_upload_queue(upload);
        gpu.upload_queue = upload;
        qa = coh->register_queue(CompletionDomainType::GraphicsQueue);
        qb = coh->register_queue(CompletionDomainType::ComputeQueue);
    }

    CoherencyTexture add(const void* at, std::uint64_t span, std::vector<CoherencySubresource> subs,
                         std::shared_ptr<FakeTexture>& out) {
        out = std::make_shared<FakeTexture>();
        out->bytes.assign(span, 0);
        out->subs = subs;
        CoherencyTextureDesc d;
        d.address = reinterpret_cast<std::uintptr_t>(at);
        d.span = span;
        d.subresources = std::move(subs);
        d.gpu_writable = true;
        const auto h = coh->register_texture(d, out);
        EXPECT_TRUE(h.has_value());
        return h.value_or(0);
    }

    // A submission that reads every live texture.
    pz::core::Result<UploadWait> submit_reading_all() {
        SubmissionAccess a;
        a.reads_all_textures = true;
        return coh->before_submission(qa, a);
    }

    pz::core::Result<UploadWait> submit_reading(CoherencyTexture t) {
        const SubresourceAccess r{t, kAllSubresources, false};
        SubmissionAccess a;
        a.reads = std::span<const SubresourceAccess>{&r, 1};
        return coh->before_submission(qa, a);
    }

    void gpu_wrote(CoherencyQueue q, std::uint64_t fence, CoherencyTexture t, std::uint32_t sub = kAllSubresources) {
        const SubresourceAccess w{t, sub, true};
        coh->after_submission(q, fence, std::span<const SubresourceAccess>{&w, 1});
    }

    FakeGpu gpu;  // outlives the component (its callbacks)
    std::unique_ptr<ConsoleCoherency> coh;
    CoherencyQueue upload{0};
    CoherencyQueue qa{0};
    CoherencyQueue qb{0};
};

TEST(ConsoleCoherency, StateTransitionsAndNoUploadOfSynchronisedSubresource) {
    Mem mem{64 * 1024};
    Rig rig;
    std::shared_ptr<FakeTexture> ft;
    const auto t = rig.add(mem.p, 32 * 1024, {{0, 16 * 1024}, {16 * 1024, 16 * 1024}}, ft);
    EXPECT_TRUE(rig.coh->cpu_dirty(t, 0));  // the memory's contents, never uploaded

    auto w = rig.submit_reading_all();
    ASSERT_TRUE(w.has_value());
    EXPECT_EQ(w->queue, rig.upload);
    EXPECT_EQ(w->value, 1u);
    rig.coh->poll();
    auto c = rig.coh->counters();
    EXPECT_EQ(c.uploads, 2u);
    EXPECT_EQ(c.bytes_uploaded, 32u * 1024u);
    EXPECT_EQ(c.cpu_synchronised, 2u);
    EXPECT_FALSE(rig.coh->cpu_dirty(t, 0));
    const auto st = rig.coh->tracker_state(t, 0);
    ASSERT_TRUE(st.has_value());
    EXPECT_TRUE(st->cpu_dirty_ranges.empty());
    EXPECT_TRUE(st->pending_transfers.empty());
    EXPECT_EQ(st->ownership, ResourceOwnership::SharedExplicit);
    EXPECT_EQ(ft->bytes[100], 0x11);

    // Synchronised: not uploaded again.
    w = rig.submit_reading_all();
    ASSERT_TRUE(w.has_value());
    EXPECT_EQ(w->value, 0u);
    c = rig.coh->counters();
    EXPECT_EQ(c.uploads, 2u);
    EXPECT_EQ(c.uploads_avoided, 2u);

    // A CPU write to the second subresource: only it goes up.
    poke(mem.p + 20 * 1024, 0x22);
    ASSERT_TRUE(rig.submit_reading_all().has_value());
    rig.coh->poll();
    c = rig.coh->counters();
    EXPECT_EQ(c.uploads, 3u);
    EXPECT_EQ(c.uploads_avoided, 3u);
    EXPECT_EQ(c.cpu_dirtied, 1u);
    EXPECT_EQ(c.cpu_synchronised, 3u);
    EXPECT_EQ(ft->bytes[20 * 1024], 0x22);
    EXPECT_EQ(c.protection_changes, 0u);
    EXPECT_EQ(c.faults, 0u);
}

TEST(ConsoleCoherency, GpuOwnedIsNotUploadedOverAndAFaultReadsTheGpuBytesOnce) {
    Mem mem{64 * 1024};
    Rig rig;
    std::shared_ptr<FakeTexture> ft;
    const auto t = rig.add(mem.p, 32 * 1024, {{0, 32 * 1024}}, ft);
    ASSERT_TRUE(rig.submit_reading_all().has_value());
    rig.coh->poll();

    rig.gpu.write(*ft, 0, 0xAB);
    rig.gpu.completed[rig.qa] = 3;
    rig.gpu_wrote(rig.qa, 5, t);
    EXPECT_TRUE(rig.coh->gpu_owned(t, 0));
    EXPECT_EQ(rig.coh->protected_page_count(), 8u);
    EXPECT_EQ(protection_of(mem.p), static_cast<DWORD>(PAGE_NOACCESS));
    auto c = rig.coh->counters();
    EXPECT_EQ(c.protection_changes, 1u);  // one run
    EXPECT_EQ(c.to_gpu_owned, 1u);
    const auto st = rig.coh->tracker_state(t, 0);
    ASSERT_TRUE(st.has_value());
    EXPECT_EQ(st->ownership, ResourceOwnership::GpuExclusive);
    EXPECT_FALSE(st->gpu_dirty_ranges.empty());

    // Never uploaded over, whatever the CPU claims.
    rig.coh->note_cpu_write(t);
    ASSERT_TRUE(rig.submit_reading_all().has_value());
    EXPECT_EQ(rig.coh->counters().uploads, 1u);

    // The first CPU access waits for that write's fence only and sees the GPU's bytes.
    EXPECT_EQ(peek(mem.p + 100), 0xAB);
    EXPECT_EQ(peek(mem.p + 31 * 1024), 0xAB);
    c = rig.coh->counters();
    EXPECT_EQ(c.faults, 1u);
    EXPECT_EQ(c.readbacks, 1u);
    EXPECT_EQ(c.bytes_read_back, 32u * 1024u);
    EXPECT_EQ(c.to_cpu_owned, 1u);
    EXPECT_EQ(c.fence_waits, 1u);
    EXPECT_EQ(c.protection_changes, 2u);
    ASSERT_EQ(rig.gpu.waits.size(), 1u);
    EXPECT_EQ(rig.gpu.waits[0], std::make_pair(rig.qa, std::uint64_t{5}));
    EXPECT_FALSE(rig.coh->gpu_owned(t, 0));
    const auto after = rig.coh->tracker_state(t, 0);
    ASSERT_TRUE(after.has_value());
    EXPECT_TRUE(after->gpu_dirty_ranges.empty());
    EXPECT_EQ(after->ownership, ResourceOwnership::SharedExplicit);

    // The readback is not a CPU write: nothing goes up.
    ASSERT_TRUE(rig.submit_reading_all().has_value());
    EXPECT_EQ(rig.coh->counters().uploads, 1u);

    // A CPU write after that is uploaded before the next dependent submission.
    poke(mem.p + 7, 0x5A);
    ASSERT_TRUE(rig.submit_reading(t).has_value());
    c = rig.coh->counters();
    EXPECT_EQ(c.uploads, 2u);
    EXPECT_EQ(ft->bytes[7], 0x5A);
    EXPECT_EQ(ft->bytes[8], 0xAB);
    EXPECT_EQ(c.faults, 1u);
}

TEST(ConsoleCoherency, TwoQueuesTheCpuWaitsOnlyForTheLatestWritePerQueue) {
    Mem mem{64 * 1024};
    Rig rig;
    std::shared_ptr<FakeTexture> ft;
    const auto t = rig.add(mem.p, 32 * 1024, {{0, 16 * 1024}, {16 * 1024, 16 * 1024}}, ft);
    ASSERT_TRUE(rig.submit_reading_all().has_value());
    rig.coh->poll();

    rig.gpu.write(*ft, 0, 0xA0);
    rig.gpu.write(*ft, 1, 0xB1);
    rig.gpu_wrote(rig.qa, 10, t, 0);
    rig.gpu_wrote(rig.qb, 20, t, 0);
    rig.gpu_wrote(rig.qb, 30, t, 1);
    EXPECT_EQ(rig.coh->counters().readbacks_avoided, 1u);  // queue B's write superseded queue A's unread

    EXPECT_EQ(peek(mem.p + 16 * 1024 + 3), 0xB1);  // subresource 1: queue B only
    ASSERT_EQ(rig.gpu.waits.size(), 1u);
    EXPECT_EQ(rig.gpu.waits[0], std::make_pair(rig.qb, std::uint64_t{30}));
    EXPECT_TRUE(rig.coh->gpu_owned(t, 0));

    EXPECT_EQ(peek(mem.p + 3), 0xA0);  // subresource 0: queue B passed 20 already, only queue A is waited for
    ASSERT_EQ(rig.gpu.waits.size(), 2u);
    EXPECT_EQ(rig.gpu.waits[1], std::make_pair(rig.qa, std::uint64_t{10}));
    const auto c = rig.coh->counters();
    EXPECT_EQ(c.faults, 2u);
    EXPECT_EQ(c.readbacks, 2u);
    EXPECT_EQ(c.fence_waits, 2u);
}

// One queue's fence values reaching the component out of order (two threads submitting on one queue): the
// subresource completes at the highest value either way, and a CPU access waits for that one.
TEST(ConsoleCoherency, OneQueuesValuesOutOfOrderTheCpuWaitsForTheHighest) {
    Mem mem{64 * 1024};
    Rig rig;
    std::shared_ptr<FakeTexture> ft;
    const auto t = rig.add(mem.p, 16 * 1024, {{0, 16 * 1024}}, ft);
    ASSERT_TRUE(rig.submit_reading_all().has_value());
    rig.coh->poll();
    rig.gpu.write(*ft, 0, 0x6E);
    rig.gpu_wrote(rig.qa, 7, t);  // the later submission's value first
    rig.gpu_wrote(rig.qa, 6, t);
    EXPECT_TRUE(rig.coh->gpu_owned(t, 0));
    const auto st = rig.coh->tracker_state(t, 0);
    ASSERT_TRUE(st.has_value());
    std::uint64_t on_qa = 0;
    for (const auto& d : st->active_dependencies) {
        if (d.domain.value() == rig.qa) {
            on_qa = d.required_epoch;
        }
    }
    EXPECT_EQ(on_qa, 7u);
    EXPECT_EQ(peek(mem.p + 9), 0x6E);
    ASSERT_EQ(rig.gpu.waits.size(), 1u);
    EXPECT_EQ(rig.gpu.waits[0], std::make_pair(rig.qa, std::uint64_t{7}));
    const auto c = rig.coh->counters();
    EXPECT_EQ(c.to_gpu_owned, 1u);
    EXPECT_EQ(c.readbacks_avoided, 1u);  // the second call is a write superseded unread
    EXPECT_EQ(c.readbacks, 1u);
}

// A submission on another queue that changes the host state of a GPU-owned texture (a barrier, a copy queue's decay)
// without writing it: the CPU's readback waits for that submission as well as for the write - exactly those two
// fences, never a queue that did neither - and a readback already under way when it came is not taken.
TEST(ConsoleCoherency, AnotherQueuesStateChangeIsWaitedForBeforeTheReadback) {
    Mem mem{64 * 1024};
    Rig rig;
    std::shared_ptr<FakeTexture> ft;
    std::shared_ptr<FakeTexture> other_ft;
    const auto t = rig.add(mem.p, 16 * 1024, {{0, 16 * 1024}}, ft);
    const auto other = rig.add(mem.p + 32 * 1024, 16 * 1024, {{0, 16 * 1024}}, other_ft);
    ASSERT_TRUE(rig.submit_reading_all().has_value());
    rig.coh->poll();
    rig.gpu.write(*ft, 0, 0x5C);
    rig.gpu_wrote(rig.qa, 3, t);
    // qb changes the state of t (and of the CPU-owned `other`, which stays the CPU's), and writes nothing.
    const SubresourceAccess changes[] = {{t, kAllSubresources, false}, {other, 0, false}};
    rig.coh->after_submission(rig.qb, 9, {}, changes);
    EXPECT_FALSE(rig.coh->gpu_owned(other, 0));
    (void)peek(mem.p + 32 * 1024 + 5);  // `other` is open: no wait, no readback
    EXPECT_TRUE(rig.gpu.waits.empty());
    EXPECT_EQ(rig.gpu.readbacks, 0);
    EXPECT_EQ(peek(mem.p + 5), 0x5C);
    ASSERT_EQ(rig.gpu.waits.size(), 2u);
    std::sort(rig.gpu.waits.begin(), rig.gpu.waits.end());
    EXPECT_EQ(rig.gpu.waits[0], std::make_pair(rig.qa, std::uint64_t{3}));
    EXPECT_EQ(rig.gpu.waits[1], std::make_pair(rig.qb, std::uint64_t{9}));
    const auto c = rig.coh->counters();
    EXPECT_EQ(c.to_gpu_owned, 1u);  // a state change alone does not make a texture the GPU's
    EXPECT_EQ(c.readbacks, 1u);
    EXPECT_EQ(c.readbacks_avoided, 0u);

    // Under way: the readback started from the write's fences alone, and a state change on qb came meanwhile (from
    // the readback callback, as a submission on another thread may). That result is not taken; the next one waits
    // for qb too and is.
    rig.gpu.write(*ft, 0, 0x5D);
    rig.gpu_wrote(rig.qa, 4, t);
    rig.gpu.waits.clear();
    rig.gpu.completed[rig.qa].store(0);
    rig.gpu.completed[rig.qb].store(0);
    bool changed = false;
    rig.gpu.on_readback = [&] {
        if (!changed) {
            changed = true;
            const SubresourceAccess change{t, kAllSubresources, false};
            rig.coh->after_submission(rig.qb, 10, {}, std::span<const SubresourceAccess>{&change, 1});
        }
    };
    EXPECT_EQ(peek(mem.p + 5), 0x5D);
    rig.gpu.on_readback = nullptr;
    EXPECT_TRUE(changed);
    EXPECT_FALSE(rig.coh->gpu_owned(t, 0));
    EXPECT_NE(std::find(rig.gpu.waits.begin(), rig.gpu.waits.end(), std::make_pair(rig.qb, std::uint64_t{10})),
              rig.gpu.waits.end());
    EXPECT_EQ(rig.coh->counters().readbacks, 2u);  // the first attempt's result was dropped, not counted
}

// Many threads giving one queue's values for overlapping textures at once: every texture ends GPU-owned once, its
// pages closed, and its CPU access waits for exactly the highest value any thread gave it.
TEST(ConsoleCoherency, ConcurrentSubmissionsOfOneQueueKeepEveryTexturesHighestValue) {
    constexpr int kTextures = 8;
    constexpr int kThreads = 8;
    constexpr int kPerThread = 64;
    Mem mem{kTextures * kPage};
    Rig rig;
    std::vector<std::shared_ptr<FakeTexture>> fts(kTextures);
    std::vector<CoherencyTexture> ts;
    for (int i = 0; i < kTextures; ++i) {
        ts.push_back(rig.add(mem.p + i * kPage, kPage, {{0, kPage}}, fts[i]));
    }
    ASSERT_TRUE(rig.submit_reading_all().has_value());
    rig.coh->poll();
    for (int i = 0; i < kTextures; ++i) {
        rig.gpu.write(*fts[i], 0, static_cast<std::uint8_t>(0x30 + i));
    }
    std::atomic<std::uint64_t> next{0};
    std::array<std::atomic<std::uint64_t>, kTextures> highest{};
    std::vector<std::thread> threads;
    for (int k = 0; k < kThreads; ++k) {
        threads.emplace_back([&, k] {
            for (int j = 0; j < kPerThread; ++j) {
                const int i = (k + j) % kTextures;
                const std::uint64_t v = next.fetch_add(1) + 1;
                rig.gpu_wrote(rig.qa, v, ts[i]);
                std::uint64_t cur = highest[i].load();
                while (cur < v && !highest[i].compare_exchange_weak(cur, v)) {
                }
            }
        });
    }
    for (auto& th : threads) {
        th.join();
    }
    auto c = rig.coh->counters();
    EXPECT_EQ(c.to_gpu_owned, static_cast<std::uint64_t>(kTextures));
    EXPECT_EQ(c.readbacks_avoided, static_cast<std::uint64_t>(kThreads * kPerThread - kTextures));
    EXPECT_EQ(rig.coh->protected_page_count(), static_cast<std::size_t>(kTextures));
    for (int i = 0; i < kTextures; ++i) {
        rig.gpu.completed[rig.qa].store(0);  // each access waits for its own texture's value
        EXPECT_EQ(peek(mem.p + i * kPage + 100), static_cast<std::uint8_t>(0x30 + i)) << i;
        ASSERT_EQ(rig.gpu.waits.size(), static_cast<std::size_t>(i + 1));
        EXPECT_EQ(rig.gpu.waits[i], std::make_pair(rig.qa, highest[i].load())) << i;
    }
    c = rig.coh->counters();
    EXPECT_EQ(c.readbacks, static_cast<std::uint64_t>(kTextures));
    EXPECT_EQ(rig.coh->protected_page_count(), 0u);
}

TEST(ConsoleCoherency, AliasingTexturesSynchronisingOneIsACpuChangeOfTheOther) {
    Mem mem{64 * 1024};
    Rig rig;
    std::shared_ptr<FakeTexture> fx;
    std::shared_ptr<FakeTexture> fy;
    const auto x = rig.add(mem.p, 16 * 1024, {{0, 16 * 1024}}, fx);
    const auto y = rig.add(mem.p, 16 * 1024, {{0, 16 * 1024}}, fy);
    ASSERT_TRUE(rig.submit_reading_all().has_value());
    rig.coh->poll();
    EXPECT_EQ(rig.coh->counters().uploads, 2u);

    rig.gpu.write(*fx, 0, 0x7E);
    rig.gpu.completed[rig.qa] = 1;
    rig.gpu_wrote(rig.qa, 1, x);
    // The console's memory under Y holds X's GPU bytes now: a submission reading Y first reads X back (no
    // fault), then uploads Y from that memory.
    ASSERT_TRUE(rig.submit_reading(y).has_value());
    auto c = rig.coh->counters();
    EXPECT_EQ(c.readbacks, 1u);
    EXPECT_EQ(c.alias_synchronisations, 1u);
    EXPECT_EQ(c.uploads, 3u);
    EXPECT_EQ(c.faults, 0u);
    EXPECT_EQ(fy->bytes[9], 0x7E);
    EXPECT_FALSE(rig.coh->gpu_owned(x, 0));
    EXPECT_FALSE(rig.coh->cpu_dirty(x, 0));
    EXPECT_EQ(peek(mem.p + 9), 0x7E);
    EXPECT_EQ(rig.coh->counters().faults, 0u);

    // Nothing changed since: reading Y again moves nothing.
    ASSERT_TRUE(rig.submit_reading(y).has_value());
    c = rig.coh->counters();
    EXPECT_EQ(c.readbacks, 1u);
    EXPECT_EQ(c.uploads, 3u);

    // A submission that reads only X while Y is GPU-owned: Y is read back, X goes up with Y's bytes.
    rig.gpu.write(*fy, 0, 0x7F);
    rig.gpu_wrote(rig.qa, 1, y);
    ASSERT_TRUE(rig.submit_reading(x).has_value());
    c = rig.coh->counters();
    EXPECT_EQ(c.readbacks, 2u);
    EXPECT_EQ(c.alias_synchronisations, 2u);
    EXPECT_EQ(c.uploads, 4u);
    EXPECT_EQ(fx->bytes[16 * 1024 - 1], 0x7F);
}

TEST(ConsoleCoherency, AnAliasOnlySharingThePageIsNotSynchronised) {
    Mem mem{64 * 1024};
    Rig rig;
    std::shared_ptr<FakeTexture> fx;
    std::shared_ptr<FakeTexture> fy;
    // X: bytes [0, 2048) of page 0; Y: bytes [2048, 4096) of the same page.
    const auto x = rig.add(mem.p, 2048, {{0, 2048}}, fx);
    const auto y = rig.add(mem.p + 2048, 2048, {{0, 2048}}, fy);
    ASSERT_TRUE(rig.submit_reading_all().has_value());
    rig.coh->poll();
    rig.gpu.write(*fx, 0, 0x55);
    rig.gpu.completed[rig.qa] = 1;
    rig.gpu_wrote(rig.qa, 1, x);
    ASSERT_TRUE(rig.submit_reading(y).has_value());
    const auto c = rig.coh->counters();
    EXPECT_EQ(c.readbacks, 0u);
    EXPECT_EQ(c.alias_synchronisations, 0u);
    EXPECT_EQ(c.uploads, 2u);
    EXPECT_TRUE(rig.coh->gpu_owned(x, 0));
}

TEST(ConsoleCoherency, ClosingRemembersEachPagesProtectionAndGivesItBack) {
    Mem mem{64 * 1024};
    Rig rig;
    std::shared_ptr<FakeTexture> ft;
    DWORD old = 0;
    // Page 1 read-only, page 2 executable as well: the title's own protections.
    ASSERT_NE(VirtualProtect(mem.p + kPage, kPage, PAGE_READONLY, &old), 0);
    ASSERT_NE(VirtualProtect(mem.p + 2 * kPage, kPage, PAGE_EXECUTE_READWRITE, &old), 0);
    const auto t = rig.add(mem.p, 4 * kPage, {{0, 4 * kPage}}, ft);
    ASSERT_TRUE(rig.submit_reading_all().has_value());
    rig.coh->poll();
    rig.gpu.write(*ft, 0, 0x4C);
    rig.gpu.completed[rig.qa] = 1;
    rig.gpu_wrote(rig.qa, 1, t);
    for (std::size_t i = 0; i < 4; ++i) {
        EXPECT_EQ(protection_of(mem.p + i * kPage), static_cast<DWORD>(PAGE_NOACCESS)) << i;
    }
    EXPECT_EQ(rig.coh->counters().protection_changes, 1u);  // one run closed

    EXPECT_EQ(peek(mem.p + 10), 0x4C);
    EXPECT_EQ(protection_of(mem.p), static_cast<DWORD>(PAGE_READWRITE));
    EXPECT_EQ(protection_of(mem.p + kPage), static_cast<DWORD>(PAGE_READONLY));
    EXPECT_EQ(protection_of(mem.p + 2 * kPage), static_cast<DWORD>(PAGE_EXECUTE_READWRITE));
    EXPECT_EQ(protection_of(mem.p + 3 * kPage), static_cast<DWORD>(PAGE_READWRITE));
    EXPECT_EQ(peek(mem.p + kPage + 5), 0x4C);  // the read-only page holds the GPU's bytes too
    // Closed once; pages 0, 2 and 3 given back at once (writable already: three runs of equal protection); the
    // read-only page made writable for the readback, then given back.
    const auto c = rig.coh->counters();
    EXPECT_EQ(c.protection_changes, 1u + 3u + 1u + 1u);
    EXPECT_EQ(c.readbacks, 1u);

    // Closed and given back again: still the title's own protections.
    rig.gpu_wrote(rig.qa, 1, t);
    EXPECT_EQ(protection_of(mem.p + kPage), static_cast<DWORD>(PAGE_NOACCESS));
    EXPECT_EQ(peek(mem.p + 3 * kPage), 0x4C);
    EXPECT_EQ(protection_of(mem.p + kPage), static_cast<DWORD>(PAGE_READONLY));
    EXPECT_EQ(protection_of(mem.p + 2 * kPage), static_cast<DWORD>(PAGE_EXECUTE_READWRITE));
    VirtualProtect(mem.p, 4 * kPage, PAGE_READWRITE, &old);
}

TEST(ConsoleCoherency, AWriteStalledBehindACpuSignalGivesTheMemoryAsItIsAndClosesItLater) {
    Mem mem{64 * 1024};
    Rig rig;
    std::shared_ptr<FakeTexture> ft;
    const auto t = rig.add(mem.p, 16 * 1024, {{0, 16 * 1024}}, ft);
    ASSERT_TRUE(rig.submit_reading_all().has_value());
    rig.coh->poll();

    // The write's queue waits for a fence a CPU thread is to signal: the write has not run.
    rig.gpu.completed[rig.qa] = 3;
    rig.gpu_wrote(rig.qa, 5, t);
    rig.gpu.stalled = true;
    EXPECT_EQ(peek(mem.p + 100), 0x11);  // the memory as it is, no hang
    auto c = rig.coh->counters();
    EXPECT_EQ(c.stalled_waits, 1u);
    EXPECT_EQ(c.faults, 1u);
    EXPECT_EQ(c.readbacks, 0u);
    EXPECT_EQ(rig.gpu.stalled_waits, 1);
    EXPECT_TRUE(rig.coh->gpu_owned(t, 0));
    EXPECT_EQ(protection_of(mem.p), static_cast<DWORD>(PAGE_READWRITE));
    EXPECT_EQ(rig.coh->protected_page_count(), 0u);
    // Open meanwhile: further accesses neither fault nor wait again; not uploaded over either.
    EXPECT_EQ(peek(mem.p + 15 * 1024), 0x11);
    EXPECT_TRUE(rig.coh->prepare_cpu_access(reinterpret_cast<std::uintptr_t>(mem.p), 64, CpuAccess::Read));
    ASSERT_TRUE(rig.submit_reading_all().has_value());
    rig.coh->poll();
    c = rig.coh->counters();
    EXPECT_EQ(c.faults, 1u);
    EXPECT_EQ(c.stalled_waits, 1u);
    EXPECT_EQ(c.uploads, 1u);
    EXPECT_EQ(rig.gpu.stalled_waits, 1);

    // The CPU signals, the write runs: the pages close again, the next access reads the GPU's bytes.
    rig.gpu.stalled = false;
    rig.gpu.write(*ft, 0, 0x6E);
    rig.gpu.completed[rig.qa] = 5;
    rig.coh->poll();
    EXPECT_EQ(protection_of(mem.p), static_cast<DWORD>(PAGE_NOACCESS));
    EXPECT_EQ(peek(mem.p + 100), 0x6E);
    c = rig.coh->counters();
    EXPECT_EQ(c.faults, 2u);
    EXPECT_EQ(c.readbacks, 1u);
    EXPECT_FALSE(rig.coh->gpu_owned(t, 0));
    EXPECT_EQ(protection_of(mem.p), static_cast<DWORD>(PAGE_READWRITE));
}

// Two views of the same pages (a pagefile section mapped twice) and, optionally, a third one as the host's view.
struct AliasedPages {
    AliasedPages() {
        section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, kSize, nullptr);
        a = static_cast<std::uint8_t*>(MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, kSize));
        b = static_cast<std::uint8_t*>(MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, kSize));
        host = static_cast<std::uint8_t*>(MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, kSize));
    }
    ~AliasedPages() {
        UnmapViewOfFile(host);
        UnmapViewOfFile(b);
        UnmapViewOfFile(a);
        CloseHandle(section);
    }
    BackingResolver resolver(bool with_host_view) const {
        const auto va = reinterpret_cast<std::uintptr_t>(a);
        const auto vb = reinterpret_cast<std::uintptr_t>(b);
        std::uint8_t* const h = host;
        BackingResolver r;
        r.backing_of = [va, vb](std::uintptr_t page, BackingPage& out) {
            if (page >= va && page < va + kSize) {
                out = BackingPage{7, page - va};
                return true;
            }
            if (page >= vb && page < vb + kSize) {
                out = BackingPage{7, page - vb};
                return true;
            }
            return false;
        };
        r.views_of = [va, vb](const BackingPage& p, std::vector<std::uintptr_t>& views) {
            views.push_back(va + p.offset);
            views.push_back(vb + p.offset);
        };
        if (with_host_view) {
            r.host_view = [h](const BackingPage& p) { return h + p.offset; };
        }
        return r;
    }
    static constexpr DWORD kSize = 64 * 1024;
    HANDLE section{nullptr};
    std::uint8_t* a{nullptr};
    std::uint8_t* b{nullptr};
    std::uint8_t* host{nullptr};
};

TEST(ConsoleCoherency, PhysicalPageAliasesAreProtectedAndSynchronisedTogether) {
    AliasedPages pages;
    ASSERT_NE(pages.a, nullptr);
    ASSERT_NE(pages.b, nullptr);
    Rig rig{hash_source(), pages.resolver(false)};
    std::shared_ptr<FakeTexture> ft;
    const auto t = rig.add(pages.a, 16 * 1024, {{0, 16 * 1024}}, ft);
    ASSERT_TRUE(rig.submit_reading_all().has_value());
    rig.coh->poll();

    rig.gpu.write(*ft, 0, 0x3C);
    rig.gpu.completed[rig.qa] = 1;
    rig.gpu_wrote(rig.qa, 1, t);
    EXPECT_EQ(protection_of(pages.a), static_cast<DWORD>(PAGE_NOACCESS));
    EXPECT_EQ(protection_of(pages.b), static_cast<DWORD>(PAGE_NOACCESS));
    EXPECT_EQ(rig.coh->protected_page_count(), 4u);  // backing pages, whichever view
    EXPECT_EQ(rig.coh->counters().protection_changes, 2u);

    // A read through the other view synchronises the same state.
    EXPECT_EQ(peek(pages.b + 5000), 0x3C);
    EXPECT_EQ(peek(pages.a + 5000), 0x3C);
    auto c = rig.coh->counters();
    EXPECT_EQ(c.faults, 1u);
    EXPECT_EQ(c.readbacks, 1u);
    EXPECT_EQ(c.protection_changes, 4u);
    EXPECT_EQ(protection_of(pages.a), static_cast<DWORD>(PAGE_READWRITE));

    // A CPU write through the alias is a change of the texture registered through the first view.
    poke(pages.b + 6000, 0x44);
    ASSERT_TRUE(rig.submit_reading(t).has_value());
    EXPECT_EQ(rig.coh->counters().uploads, 2u);
    EXPECT_EQ(ft->bytes[6000], 0x44);
}

TEST(ConsoleCoherency, HostViewWritesTheReadbackWhileTheTitlesViewsStayClosed) {
    AliasedPages pages;
    Rig rig{hash_source(), pages.resolver(true)};
    std::shared_ptr<FakeTexture> ft;
    const auto t = rig.add(pages.a, 16 * 1024, {{0, 16 * 1024}}, ft);
    ASSERT_TRUE(rig.submit_reading_all().has_value());
    rig.coh->poll();
    rig.gpu.write(*ft, 0, 0x5D);
    rig.gpu.completed[rig.qa] = 1;
    rig.gpu_wrote(rig.qa, 1, t);
    DWORD during_a = 0;
    DWORD during_b = 0;
    rig.gpu.on_readback = [&] {
        during_a = protection_of(pages.a);
        during_b = protection_of(pages.b);
    };
    EXPECT_EQ(peek(pages.a + 10), 0x5D);
    EXPECT_EQ(during_a, static_cast<DWORD>(PAGE_NOACCESS));
    EXPECT_EQ(during_b, static_cast<DWORD>(PAGE_NOACCESS));
    EXPECT_EQ(peek(pages.b + 16 * 1024 - 1), 0x5D);
    EXPECT_EQ(rig.coh->counters().readbacks, 1u);
    // The host view's write is not a title write.
    ASSERT_TRUE(rig.submit_reading(t).has_value());
    EXPECT_EQ(rig.coh->counters().uploads, 1u);
}

// What the runtime's claims do (GuestProcessServices::claim_guest_memory / unclaim_guest_memory), on plain
// memory: a claim takes each page's current host protection as the title's; the title's VirtualProtect /
// VirtualQuery of a claimed page change / read that one; unclaim gives it to the host again.
struct FakeClaims {
    bool claim(std::uintptr_t a, std::uint64_t n) {
        if (during_claim) {
            const auto f = std::move(during_claim);
            during_claim = nullptr;
            f();  // the component's lock is not held here
        }
        std::lock_guard lk{mu};
        ++claim_calls;
        if (refuse) {
            return false;
        }
        for (std::uintptr_t p = a; p < a + n; p += kPage) {
            if (!claimed.contains(p)) {
                claimed[p] = protection_of(reinterpret_cast<const void*>(p));
            }
        }
        return true;
    }
    bool unclaim(std::uintptr_t a, std::uint64_t n) {
        std::lock_guard lk{mu};
        ++unclaim_calls;
        if (fail_unclaim) {
            return false;  // as the runtime does when splitting its claim run runs out of memory
        }
        for (std::uintptr_t p = a; p < a + n; p += kPage) {
            if (const auto it = claimed.find(p); it != claimed.end()) {
                DWORD old = 0;
                VirtualProtect(reinterpret_cast<void*>(p), kPage, it->second, &old);
                claimed.erase(it);
            }
        }
        return true;
    }
    DWORD title_query(const void* page) {
        std::lock_guard lk{mu};
        const auto it = claimed.find(reinterpret_cast<std::uintptr_t>(page));
        return it != claimed.end() ? it->second : protection_of(page);
    }
    void title_protect(void* page, DWORD protection) {
        std::lock_guard lk{mu};
        if (const auto it = claimed.find(reinterpret_cast<std::uintptr_t>(page)); it != claimed.end()) {
            it->second = protection;
        } else {
            DWORD old = 0;
            VirtualProtect(page, kPage, protection, &old);
        }
    }
    std::size_t claimed_pages() {
        std::lock_guard lk{mu};
        return claimed.size();
    }
    void add_to(BackingResolver& r) {
        r.claim = [this](std::uintptr_t a, std::uint64_t n) { return claim(a, n); };
        r.unclaim = [this](std::uintptr_t a, std::uint64_t n) { return unclaim(a, n); };
    }
    BackingResolver resolver() {
        BackingResolver r = private_memory_resolver();
        add_to(r);
        return r;
    }

    std::mutex mu;
    std::map<std::uintptr_t, DWORD> claimed;
    bool refuse{false};
    bool fail_unclaim{false};
    int claim_calls{0};
    int unclaim_calls{0};
    std::function<void()> during_claim;
};

TEST(ConsoleCoherency, ClaimedPagesShowTheTitleItsOwnProtectionAndGetItsChangesBack) {
    Mem mem{64 * 1024};
    FakeClaims claims;
    Rig rig{hash_source(), claims.resolver()};
    std::shared_ptr<FakeTexture> ft;
    claims.title_protect(mem.p + kPage, PAGE_READONLY);
    const auto t = rig.add(mem.p, 4 * kPage, {{0, 4 * kPage}}, ft);
    ASSERT_TRUE(rig.submit_reading_all().has_value());
    rig.coh->poll();
    rig.gpu.write(*ft, 0, 0x4C);
    rig.gpu.completed[rig.qa] = 1;
    rig.gpu_wrote(rig.qa, 1, t);
    // Claimed in one run, closed in one: the host's protection is no-access, the title's is its own.
    auto c = rig.coh->counters();
    EXPECT_EQ(c.claims, 1u);
    EXPECT_EQ(c.claims_refused, 0u);
    EXPECT_EQ(c.protection_changes, 1u);
    EXPECT_EQ(claims.claimed_pages(), 4u);
    for (std::size_t i = 0; i < 4; ++i) {
        EXPECT_EQ(protection_of(mem.p + i * kPage), static_cast<DWORD>(PAGE_NOACCESS)) << i;
    }
    EXPECT_EQ(claims.title_query(mem.p), static_cast<DWORD>(PAGE_READWRITE));
    EXPECT_EQ(claims.title_query(mem.p + kPage), static_cast<DWORD>(PAGE_READONLY));

    // The title's own VirtualProtect of a GPU-owned page changes only what it sees: the page stays closed.
    claims.title_protect(mem.p, PAGE_READONLY);
    EXPECT_EQ(protection_of(mem.p), static_cast<DWORD>(PAGE_NOACCESS));

    // The access reads the GPU's bytes; the pages end with the title's protections, its change included.
    EXPECT_EQ(peek(mem.p + 10), 0x4C);
    EXPECT_EQ(peek(mem.p + kPage + 5), 0x4C);
    EXPECT_EQ(peek(mem.p + 3 * kPage + 5), 0x4C);
    EXPECT_EQ(protection_of(mem.p), static_cast<DWORD>(PAGE_READONLY));
    EXPECT_EQ(protection_of(mem.p + kPage), static_cast<DWORD>(PAGE_READONLY));
    EXPECT_EQ(protection_of(mem.p + 2 * kPage), static_cast<DWORD>(PAGE_READWRITE));
    EXPECT_EQ(claims.claimed_pages(), 0u);
    c = rig.coh->counters();
    // Closed; unclaimed (one run); the two read-only pages made writable for the readback, then given back.
    EXPECT_EQ(c.protection_changes, 1u + 1u + 1u + 1u);
    EXPECT_EQ(c.readbacks, 1u);
    EXPECT_EQ(c.faults, 1u);

    // Closed again: claimed again, with the protections the title has now.
    rig.gpu_wrote(rig.qa, 1, t);
    EXPECT_EQ(rig.coh->counters().claims, 2u);
    EXPECT_EQ(claims.title_query(mem.p), static_cast<DWORD>(PAGE_READONLY));
    EXPECT_EQ(protection_of(mem.p), static_cast<DWORD>(PAGE_NOACCESS));
    EXPECT_EQ(peek(mem.p + 2 * kPage), 0x4C);
    EXPECT_EQ(protection_of(mem.p), static_cast<DWORD>(PAGE_READONLY));
    EXPECT_EQ(protection_of(mem.p + 2 * kPage), static_cast<DWORD>(PAGE_READWRITE));
    DWORD old = 0;
    VirtualProtect(mem.p, 4 * kPage, PAGE_READWRITE, &old);
}

TEST(ConsoleCoherency, AClaimTheRuntimeRefusesLeavesTheComponentsOwnProtection) {
    Mem mem{64 * 1024};
    FakeClaims claims;
    claims.refuse = true;
    Rig rig{hash_source(), claims.resolver()};
    std::shared_ptr<FakeTexture> ft;
    const auto t = rig.add(mem.p, 4 * kPage, {{0, 4 * kPage}}, ft);
    ASSERT_TRUE(rig.submit_reading_all().has_value());
    rig.coh->poll();
    rig.gpu.write(*ft, 0, 0x4D);
    rig.gpu.completed[rig.qa] = 1;
    rig.gpu_wrote(rig.qa, 1, t);
    EXPECT_EQ(protection_of(mem.p), static_cast<DWORD>(PAGE_NOACCESS));
    EXPECT_EQ(peek(mem.p + 10), 0x4D);
    EXPECT_EQ(protection_of(mem.p), static_cast<DWORD>(PAGE_READWRITE));
    // Not asked again for the same views.
    rig.gpu_wrote(rig.qa, 1, t);
    EXPECT_EQ(peek(mem.p + 10), 0x4D);
    const auto c = rig.coh->counters();
    EXPECT_EQ(c.claims, 1u);
    EXPECT_EQ(c.claims_refused, 4u);
    EXPECT_EQ(c.protection_changes, 4u);  // closed and given back, twice
    EXPECT_EQ(claims.claim_calls, 1);
    EXPECT_EQ(claims.unclaim_calls, 0);
}

TEST(ConsoleCoherency, AnotherQueueClosingAPageWhileItIsBeingClaimedIsNeverLost) {
    Mem mem{64 * 1024};
    FakeClaims claims;
    Rig rig{hash_source(), claims.resolver()};
    std::shared_ptr<FakeTexture> f1;
    std::shared_ptr<FakeTexture> f2;
    const auto t1 = rig.add(mem.p, 4 * kPage, {{0, 4 * kPage}}, f1);
    const auto t2 = rig.add(mem.p, 4 * kPage, {{0, 4 * kPage}}, f2);  // the same memory
    ASSERT_TRUE(rig.submit_reading_all().has_value());
    rig.coh->poll();
    rig.gpu.write(*f1, 0, 0x7A);
    rig.gpu.write(*f2, 0, 0x7A);
    rig.gpu.completed[rig.qa] = 1;
    rig.gpu.completed[rig.qb] = 1;
    // While the first submission's claim is made (outside the component's lock), a submission on the other queue
    // writes the alias: it closes the pages at once, the way it does without claims (its claim may already
    // have taken no-access as the title's protection).
    DWORD during = 0;
    DWORD title_during = 0;
    claims.during_claim = [&] {
        rig.gpu_wrote(rig.qb, 1, t2);
        during = protection_of(mem.p);
        title_during = claims.title_query(mem.p);
    };
    rig.gpu_wrote(rig.qa, 1, t1);
    EXPECT_EQ(during, static_cast<DWORD>(PAGE_NOACCESS));
    EXPECT_EQ(protection_of(mem.p), static_cast<DWORD>(PAGE_NOACCESS));
    EXPECT_EQ(claims.claimed_pages(), 0u);  // that claim was ended again
    // Residual window (b) (console_coherency.cpp LOCK ORDER): pinned, not closed. The other queue's close was made
    // as without claims, so the title saw no-access then, and sees it until the pages open again: the disturbed
    // claim is ended, not made again. The bytes are never wrong; only the title's VirtualQuery differs.
    EXPECT_EQ(title_during, static_cast<DWORD>(PAGE_NOACCESS));
    EXPECT_EQ(claims.title_query(mem.p), static_cast<DWORD>(PAGE_NOACCESS));
    auto c = rig.coh->counters();
    EXPECT_EQ(c.claims, 1u);
    EXPECT_EQ(c.protection_changes, 3u);  // the other queue's close, the unclaim, no-access again
    EXPECT_EQ(peek(mem.p + 3 * kPage), 0x7A);
    EXPECT_EQ(protection_of(mem.p), static_cast<DWORD>(PAGE_READWRITE));
    c = rig.coh->counters();
    EXPECT_EQ(c.readbacks, 2u);
    EXPECT_EQ(c.protection_changes, 4u);
}

// Residual window (a) (console_coherency.cpp LOCK ORDER): pinned, not closed. A stalled write's pages are open with
// the title's protection; once the write completed they close again from poll_locked, which may run on the fault
// path and so cannot release the lock to claim: they close as without claims and the title's VirtualQuery shows
// no-access until the next access reads the write back and gives its protection back.
TEST(ConsoleCoherency, PagesClosedWhenAStalledWriteCompletesAreNotClaimed) {
    Mem mem{64 * 1024};
    FakeClaims claims;
    Rig rig{hash_source(), claims.resolver()};
    std::shared_ptr<FakeTexture> ft;
    claims.title_protect(mem.p, PAGE_READONLY);
    const auto t = rig.add(mem.p, 4 * kPage, {{0, 4 * kPage}}, ft);
    ASSERT_TRUE(rig.submit_reading_all().has_value());
    rig.coh->poll();
    rig.gpu.completed[rig.qa] = 3;
    rig.gpu_wrote(rig.qa, 5, t);
    EXPECT_EQ(claims.claimed_pages(), 4u);
    rig.gpu.stalled = true;
    (void)peek(mem.p + kPage);  // stalled: the memory as it is, the pages open, unclaimed
    EXPECT_EQ(claims.claimed_pages(), 0u);
    EXPECT_EQ(protection_of(mem.p), static_cast<DWORD>(PAGE_READONLY));
    rig.gpu.stalled = false;
    rig.gpu.write(*ft, 0, 0x3D);
    rig.gpu.completed[rig.qa] = 5;
    rig.coh->poll();
    EXPECT_EQ(protection_of(mem.p + kPage), static_cast<DWORD>(PAGE_NOACCESS));
    EXPECT_EQ(claims.claimed_pages(), 0u);
    EXPECT_EQ(claims.title_query(mem.p), static_cast<DWORD>(PAGE_NOACCESS));  // the window
    EXPECT_EQ(rig.coh->counters().claims, 1u);
    EXPECT_EQ(peek(mem.p + kPage), 0x3D);
    EXPECT_EQ(protection_of(mem.p), static_cast<DWORD>(PAGE_READONLY));  // given back
    EXPECT_EQ(protection_of(mem.p + kPage), static_cast<DWORD>(PAGE_READWRITE));
    DWORD old = 0;
    VirtualProtect(mem.p, 4 * kPage, PAGE_READWRITE, &old);
}

// Memory released under a texture that lives on (its resource not released yet), then used again for a new texture
// at the same address: the page outlived its views, and the new texture's view joins it again - so a GPU write
// through the new texture closes it and the CPU reads that write (it used to stay open: the write was lost).
TEST(ConsoleCoherency, ATextureOverMemoryReleasedUnderALiveTextureGetsItsViewBack) {
    Mem mem{64 * 1024};
    Rig rig;
    std::shared_ptr<FakeTexture> f1;
    std::shared_ptr<FakeTexture> f2;
    (void)rig.add(mem.p, 4 * kPage, {{0, 4 * kPage}}, f1);
    ASSERT_TRUE(rig.submit_reading_all().has_value());
    rig.coh->poll();
    rig.coh->memory_released(reinterpret_cast<std::uintptr_t>(mem.p), 4 * kPage);
    const auto t2 = rig.add(mem.p, 4 * kPage, {{0, 4 * kPage}}, f2);
    ASSERT_TRUE(rig.submit_reading_all().has_value());
    rig.coh->poll();
    rig.gpu.write(*f2, 0, 0x2E);
    rig.gpu.completed[rig.qa] = 1;
    rig.gpu_wrote(rig.qa, 1, t2);
    EXPECT_EQ(protection_of(mem.p + kPage), static_cast<DWORD>(PAGE_NOACCESS));
    EXPECT_EQ(peek(mem.p + kPage), 0x2E);
    EXPECT_EQ(rig.coh->counters().readbacks, 1u);
}

// Residual case (c) (console_coherency.cpp LOCK ORDER): a claim whose view was released (the runtime ends its claims
// with the memory) and claimed again by a newer claim before the first finished. The stale ticket is skipped: it
// neither ends nor changes the newer claim, which alone decides the view's protection, and no claim is left over.
TEST(ConsoleCoherency, AStaleClaimOfAViewReleasedAndClaimedAgainIsSkipped) {
    Mem mem{64 * 1024};
    FakeClaims claims;
    Rig rig{hash_source(), claims.resolver()};
    std::shared_ptr<FakeTexture> f1;
    std::shared_ptr<FakeTexture> f2;
    const auto t1 = rig.add(mem.p, 4 * kPage, {{0, 4 * kPage}}, f1);
    ASSERT_TRUE(rig.submit_reading_all().has_value());
    rig.coh->poll();
    rig.gpu.completed[rig.qa] = 1;
    rig.gpu.completed[rig.qb] = 1;
    CoherencyTexture t2 = 0;
    claims.during_claim = [&] {
        const auto a = reinterpret_cast<std::uintptr_t>(mem.p);
        rig.coh->memory_released(a, 4 * kPage);
        (void)claims.unclaim(a, 4 * kPage);  // the runtime's claims end with the memory
        t2 = rig.add(mem.p, 4 * kPage, {{0, 4 * kPage}}, f2);  // mapped and used again
        rig.gpu.write(*f2, 0, 0x2F);
        rig.gpu_wrote(rig.qb, 1, t2);  // claimed again (a newer claim), closed
    };
    rig.gpu_wrote(rig.qa, 1, t1);
    ASSERT_NE(t2, 0u);
    EXPECT_EQ(protection_of(mem.p), static_cast<DWORD>(PAGE_NOACCESS));
    EXPECT_EQ(claims.claimed_pages(), 4u);  // one claim: the newer one
    EXPECT_EQ(claims.title_query(mem.p), static_cast<DWORD>(PAGE_READWRITE));
    EXPECT_EQ(peek(mem.p + kPage), 0x2F);
    EXPECT_EQ(claims.claimed_pages(), 0u);
    EXPECT_EQ(protection_of(mem.p), static_cast<DWORD>(PAGE_READWRITE));
}

// Residual window (d) (console_coherency.cpp LOCK ORDER): pinned, not closed. When the runtime cannot end a claim
// (out of memory splitting its claim run), the pages are made read-write rather than left no-access: the title's own
// protection (here read-only) is lost for them, and the runtime's claim record stays.
TEST(ConsoleCoherency, AnUnclaimTheRuntimeCannotMakeLeavesThePagesReadWrite) {
    Mem mem{64 * 1024};
    FakeClaims claims;
    Rig rig{hash_source(), claims.resolver()};
    std::shared_ptr<FakeTexture> ft;
    claims.title_protect(mem.p, PAGE_READONLY);
    const auto t = rig.add(mem.p, 4 * kPage, {{0, 4 * kPage}}, ft);
    ASSERT_TRUE(rig.submit_reading_all().has_value());
    rig.coh->poll();
    rig.gpu.write(*ft, 0, 0x3E);
    rig.gpu.completed[rig.qa] = 1;
    rig.gpu_wrote(rig.qa, 1, t);
    EXPECT_EQ(claims.claimed_pages(), 4u);
    claims.fail_unclaim = true;
    EXPECT_EQ(peek(mem.p + 2 * kPage), 0x3E);
    EXPECT_EQ(protection_of(mem.p), static_cast<DWORD>(PAGE_READWRITE));  // not the title's read-only: the window
    EXPECT_EQ(protection_of(mem.p + 2 * kPage), static_cast<DWORD>(PAGE_READWRITE));
    EXPECT_EQ(claims.claimed_pages(), 4u);
    claims.fail_unclaim = false;
    (void)claims.unclaim(reinterpret_cast<std::uintptr_t>(mem.p), 4 * kPage);
    DWORD old = 0;
    VirtualProtect(mem.p, 4 * kPage, PAGE_READWRITE, &old);
}

// Physical pages with a view the title maps later (memory_mapped): it joins the page's views, closed if the page is.
TEST(ConsoleCoherency, AViewMappedLaterJoinsItsPageAndIsClosedWithIt) {
    for (const bool with_claims : {false, true}) {
        SCOPED_TRACE(with_claims ? "claims" : "no claims");
        AliasedPages pages;
        FakeClaims claims;
        const auto va = reinterpret_cast<std::uintptr_t>(pages.a);
        const auto vb = reinterpret_cast<std::uintptr_t>(pages.b);
        auto b_mapped = std::make_shared<std::atomic<bool>>(false);
        BackingResolver r;
        r.backing_of = [va, vb, b_mapped](std::uintptr_t page, BackingPage& out) {
            if (page >= va && page < va + AliasedPages::kSize) {
                out = BackingPage{7, page - va};
                return true;
            }
            if (b_mapped->load() && page >= vb && page < vb + AliasedPages::kSize) {
                out = BackingPage{7, page - vb};
                return true;
            }
            return false;
        };
        r.views_of = [va, vb, b_mapped](const BackingPage& p, std::vector<std::uintptr_t>& views) {
            views.push_back(va + p.offset);
            if (b_mapped->load()) {
                views.push_back(vb + p.offset);
            }
        };
        if (with_claims) {
            claims.add_to(r);
        }
        Rig rig{hash_source(), r};
        std::shared_ptr<FakeTexture> ft;
        const auto t = rig.add(pages.a, 16 * 1024, {{0, 16 * 1024}}, ft);
        ASSERT_TRUE(rig.submit_reading_all().has_value());
        rig.coh->poll();
        rig.gpu.write(*ft, 0, 0x3E);
        rig.gpu.completed[rig.qa] = 1;
        rig.gpu_wrote(rig.qa, 1, t);
        EXPECT_EQ(protection_of(pages.a), static_cast<DWORD>(PAGE_NOACCESS));
        EXPECT_EQ(protection_of(pages.b), static_cast<DWORD>(PAGE_READWRITE));  // not a view yet

        b_mapped->store(true);
        rig.coh->memory_mapped(vb, AliasedPages::kSize);
        EXPECT_EQ(protection_of(pages.b), static_cast<DWORD>(PAGE_NOACCESS));
        EXPECT_EQ(protection_of(pages.b + 3 * kPage), static_cast<DWORD>(PAGE_NOACCESS));
        EXPECT_EQ(protection_of(pages.b + 4 * kPage), static_cast<DWORD>(PAGE_READWRITE));  // not texture memory
        EXPECT_EQ(rig.coh->protected_page_count(), 4u);
        if (with_claims) {
            EXPECT_EQ(claims.claimed_pages(), 8u);
            EXPECT_EQ(claims.title_query(pages.b), static_cast<DWORD>(PAGE_READWRITE));
        }

        // One readback serves both views.
        EXPECT_EQ(peek(pages.b + 5000), 0x3E);
        EXPECT_EQ(peek(pages.a + 5000), 0x3E);
        EXPECT_EQ(protection_of(pages.b), static_cast<DWORD>(PAGE_READWRITE));
        const auto c = rig.coh->counters();
        EXPECT_EQ(c.readbacks, 1u);
        EXPECT_EQ(c.faults, 1u);
        EXPECT_EQ(c.protection_changes, 4u);  // each view closed and given back
        EXPECT_EQ(c.claims, with_claims ? 2u : 0u);
        EXPECT_EQ(claims.claimed_pages(), 0u);
        // A write through the new view is a change of the texture.
        poke(pages.b + 6000, 0x45);
        ASSERT_TRUE(rig.submit_reading(t).has_value());
        EXPECT_EQ(ft->bytes[6000], 0x45);
    }
}

// The process's memory services as the core gives them, over two views of a section (AliasedPages) as one
// physical page mapped twice, with the claims of FakeClaims.
struct FakeProcess final : pz::abi::GuestProcessServices {
    FakeProcess(AliasedPages& p, FakeClaims& c) : pages(p), claims(c) {}
    pz::core::Result<std::filesystem::path> resolve_guest_read_path(std::wstring_view) const noexcept override {
        return std::unexpected(pz::core::Error::make(pz::core::ErrorCategory::UnsupportedFeature, "no files"));
    }
    pz::kernel::SandboxedFileSystem* asset_filesystem() noexcept override { return nullptr; }
    void* exit_requested_event() const noexcept override { return nullptr; }
    std::uintptr_t guest_image_base() const noexcept override { return 0; }
    pz::abi::WindowMode window_mode() const noexcept override { return pz::abi::WindowMode::Headless; }

    pz::core::Status set_guest_memory_observer(pz::abi::GuestMemoryObserver* o) noexcept override {
        observer = o;
        return {};
    }
    pz::core::Status claim_guest_memory(std::uintptr_t a, std::uint64_t n) noexcept override {
        if (claims.claim(a, n)) {
            return {};
        }
        return std::unexpected(pz::core::Error::make(pz::core::ErrorCategory::PermissionDenied, "refused"));
    }
    pz::core::Status unclaim_guest_memory(std::uintptr_t a, std::uint64_t n) noexcept override {
        (void)claims.unclaim(a, n);
        return {};
    }
    pz::core::Status guest_memory_backing(std::uintptr_t a, std::uint64_t n,
                                          std::vector<pz::abi::GuestBackingPage>& out) noexcept override {
        out.clear();
        const auto va = reinterpret_cast<std::uintptr_t>(pages.a);
        const auto vb = reinterpret_cast<std::uintptr_t>(pages.b);
        for (std::uintptr_t p = a & ~(kPage - 1); p < a + n; p += kPage) {
            pz::abi::GuestBackingPage b{};
            if (p >= va && p < va + AliasedPages::kSize) {
                b = {pz::abi::kGuestPhysicalBacking | 7u, p - va};
            } else if (p >= vb && p < vb + AliasedPages::kSize) {
                b = {pz::abi::kGuestPhysicalBacking | 7u, p - vb};
            }
            out.push_back(b);
        }
        return {};
    }
    pz::core::Status guest_memory_views(const pz::abi::GuestBackingPage& page,
                                        std::vector<std::uintptr_t>& out) noexcept override {
        out.clear();
        if (page.backing == (pz::abi::kGuestPhysicalBacking | 7u)) {
            out.push_back(reinterpret_cast<std::uintptr_t>(pages.a) + page.offset);
            out.push_back(reinterpret_cast<std::uintptr_t>(pages.b) + page.offset);
        }
        return {};
    }
    pz::core::Result<std::uint8_t*> map_guest_host_view(const pz::abi::GuestBackingPage& page,
                                                       std::uint64_t size) noexcept override {
        void* v = MapViewOfFile(pages.section, FILE_MAP_ALL_ACCESS, 0, static_cast<DWORD>(page.offset), size);
        if (v == nullptr) {
            return std::unexpected(pz::core::Error::make(pz::core::ErrorCategory::InvalidArgument, "map"));
        }
        ++mapped;
        return static_cast<std::uint8_t*>(v);
    }
    pz::core::Status unmap_guest_host_view(std::uint8_t* v) noexcept override {
        UnmapViewOfFile(v);
        ++unmapped;
        return {};
    }

    AliasedPages& pages;
    FakeClaims& claims;
    pz::abi::GuestMemoryObserver* observer{nullptr};
    std::atomic<int> mapped{0};
    std::atomic<int> unmapped{0};
};

TEST(ConsoleCoherency, TheGateRoutesTheCoresNotificationsAndKeepsOneHostViewPerPhysicalPage) {
    AliasedPages pages;
    FakeClaims claims;
    FakeProcess process{pages, claims};
    ConsoleMemoryGate gate{&process};  // outlives the component
    ASSERT_TRUE(process.set_guest_memory_observer(&gate).has_value());
    auto rig = std::make_unique<Rig>(hash_source(), gate.resolver());
    gate.attach(rig->coh.get());
    std::shared_ptr<FakeTexture> f1;
    std::shared_ptr<FakeTexture> f2;
    const auto t1 = rig->add(pages.a, 16 * 1024, {{0, 16 * 1024}}, f1);
    (void)rig->add(pages.a + 16 * 1024, 16 * 1024, {{0, 16 * 1024}}, f2);
    EXPECT_EQ(process.mapped.load(), 1);  // eight backing pages, one 64 KiB host view
    EXPECT_EQ(gate.stats().host_views_live, 1u);
    ASSERT_TRUE(rig->submit_reading_all().has_value());
    rig->coh->poll();

    rig->gpu.write(*f1, 0, 0x5E);
    rig->gpu.completed[rig->qa] = 1;
    rig->gpu_wrote(rig->qa, 1, t1);
    EXPECT_EQ(protection_of(pages.a), static_cast<DWORD>(PAGE_NOACCESS));
    EXPECT_EQ(protection_of(pages.b), static_cast<DWORD>(PAGE_NOACCESS));
    EXPECT_EQ(claims.claimed_pages(), 8u);  // both views of the four pages
    EXPECT_EQ(rig->coh->counters().claims, 2u);  // a run per view

    // A host call reading the other view (the core's prepare_cpu_access): synchronised through the host view
    // while both views stay closed, no fault.
    DWORD during = 0;
    rig->gpu.on_readback = [&] { during = protection_of(pages.b); };
    ASSERT_NE(process.observer, nullptr);
    EXPECT_TRUE(process.observer->prepare_cpu_access(reinterpret_cast<std::uintptr_t>(pages.b) + 100, 64,
                                                     pz::abi::GuestMemoryAccess::Read));
    EXPECT_EQ(during, static_cast<DWORD>(PAGE_NOACCESS));
    EXPECT_EQ(peek(pages.a + 100), 0x5E);
    EXPECT_EQ(peek(pages.b + 100), 0x5E);
    auto c = rig->coh->counters();
    EXPECT_EQ(c.cpu_access_prepared, 1u);
    EXPECT_EQ(c.faults, 0u);
    EXPECT_EQ(c.readbacks, 1u);
    EXPECT_EQ(claims.claimed_pages(), 0u);
    EXPECT_EQ(gate.stats().accesses_prepared, 1u);

    // The component goes: the gate passes nothing on any more, and its host view is unmapped.
    gate.attach(nullptr);
    rig.reset();
    EXPECT_EQ(gate.stats().host_views_live, 0u);
    EXPECT_EQ(process.unmapped.load(), 1);
    EXPECT_TRUE(process.observer->prepare_cpu_access(reinterpret_cast<std::uintptr_t>(pages.b), 64,
                                                     pz::abi::GuestMemoryAccess::Write));
    process.observer->memory_released(reinterpret_cast<std::uintptr_t>(pages.b), 4096);
    EXPECT_EQ(gate.stats().accesses_prepared, 1u);
    EXPECT_EQ(gate.stats().releases, 0u);
}

TEST(ConsoleCoherency, AGateNotificationRacingTheComponentsDestructionIsSafe) {
    Mem mem{64 * 1024};
    AliasedPages pages;
    FakeClaims claims;
    FakeProcess process{pages, claims};
    ConsoleMemoryGate gate{&process};
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> calls{0};
    std::thread notifier([&] {
        while (!stop.load()) {
            (void)gate.prepare_cpu_access(reinterpret_cast<std::uintptr_t>(mem.p), 64, pz::abi::GuestMemoryAccess::Write);
            gate.memory_released(reinterpret_cast<std::uintptr_t>(mem.p) + 32 * 1024, 4096);
            calls.fetch_add(1);
        }
    });
    for (int i = 0; i < 50; ++i) {
        auto rig = std::make_unique<Rig>();
        std::shared_ptr<FakeTexture> ft;
        (void)rig->add(mem.p, 16 * 1024, {{0, 16 * 1024}}, ft);
        gate.attach(rig->coh.get());
        const std::uint64_t seen = calls.load();
        while (calls.load() < seen + 2) {
            std::this_thread::yield();
        }
        gate.attach(nullptr);
        rig.reset();  // no notification is inside it any more
    }
    stop.store(true);
    notifier.join();
    EXPECT_GT(gate.stats().accesses_prepared, 0u);
}

TEST(ConsoleCoherency, PagesSharedWithOtherDataAndWithAnotherTexture) {
    Mem mem{64 * 1024};
    Rig rig;
    std::shared_ptr<FakeTexture> f1;
    std::shared_ptr<FakeTexture> f2;
    // T1 ends inside page 1; T2 starts there. Byte 7000 (page 1) is other data of the title's.
    const auto t1 = rig.add(mem.p, 6 * 1024, {{0, 6 * 1024}}, f1);
    const auto t2 = rig.add(mem.p + 8 * 1024 - 512, 4 * 1024, {{0, 4 * 1024}}, f2);
    ASSERT_TRUE(rig.submit_reading_all().has_value());
    rig.coh->poll();

    rig.gpu.write(*f1, 0, 0x61);
    rig.gpu.completed[rig.qa] = 1;
    rig.gpu_wrote(rig.qa, 1, t1);
    EXPECT_EQ(rig.coh->protected_page_count(), 2u);
    // T2 shares page 1 but has not changed: reading it needs no synchronisation.
    ASSERT_TRUE(rig.submit_reading(t2).has_value());
    EXPECT_EQ(rig.coh->counters().readbacks, 0u);

    // A CPU write to T2 outside the closed pages: its upload must read page 1, so T1 is synchronised first.
    poke(mem.p + 9 * 1024, 0x62);
    ASSERT_TRUE(rig.submit_reading(t2).has_value());
    auto c = rig.coh->counters();
    EXPECT_EQ(c.readbacks, 1u);
    EXPECT_EQ(c.faults, 0u);
    EXPECT_EQ(f2->bytes[9 * 1024 - (8 * 1024 - 512)], 0x62);
    EXPECT_EQ(peek(mem.p + 1000), 0x61);

    // Other data on a closed page: the access faults, everything on the page is synchronised, the write lands.
    rig.gpu.write(*f1, 0, 0x63);
    rig.gpu_wrote(rig.qa, 1, t1);
    poke(mem.p + 7000, 0x64);
    EXPECT_EQ(peek(mem.p + 7000), 0x64);
    EXPECT_EQ(peek(mem.p + 6 * 1024 - 1), 0x63);
    c = rig.coh->counters();
    EXPECT_EQ(c.faults, 1u);
    EXPECT_EQ(c.readbacks, 2u);
}

TEST(ConsoleCoherency, ConcurrentFaultsSynchroniseOnceTheOthersWaitAndResume) {
    Mem mem{128 * 1024};
    Rig rig;
    std::shared_ptr<FakeTexture> ft;
    const auto t = rig.add(mem.p, 64 * 1024, {{0, 64 * 1024}}, ft);
    ASSERT_TRUE(rig.submit_reading_all().has_value());
    rig.coh->poll();
    rig.gpu.write(*ft, 0, 0x99);
    rig.gpu_wrote(rig.qa, 1, t);
    rig.gpu.wait_sleep_ms = 50;  // the synchronising thread is slow: the others fault meanwhile

    constexpr int kThreads = 8;
    std::atomic<int> ready{0};
    std::atomic<int> ok{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
        // Four on page 0, four on other pages of the same texture.
        const std::size_t at = i < 4 ? 64 : static_cast<std::size_t>(i - 3) * 3 * kPage + 64;
        threads.emplace_back([&, at] {
            ready.fetch_add(1);
            while (ready.load() < kThreads) {
            }
            if (peek(mem.p + at) == 0x99) {
                ok.fetch_add(1);
            }
        });
    }
    for (auto& th : threads) {
        th.join();
    }
    EXPECT_EQ(ok.load(), kThreads);
    const auto c = rig.coh->counters();
    EXPECT_EQ(c.readbacks, 1u);
    EXPECT_EQ(c.faults, 1u);
    EXPECT_LE(c.faults + c.fault_waits, static_cast<std::uint64_t>(kThreads));
    EXPECT_EQ(rig.gpu.waits.size(), 1u);
}

TEST(ConsoleCoherency, ReleasedWhileGpuOwnedKeepsTheHostTextureUntilTouched) {
    Mem mem{64 * 1024};
    Rig rig;
    std::weak_ptr<FakeTexture> weak;
    {
        std::shared_ptr<FakeTexture> ft;
        const auto t = rig.add(mem.p, 16 * 1024, {{0, 16 * 1024}}, ft);
        ASSERT_TRUE(rig.submit_reading_all().has_value());
        rig.coh->poll();
        rig.gpu.write(*ft, 0, 0x71);
        rig.gpu.completed[rig.qa] = 2;
        rig.gpu_wrote(rig.qa, 2, t);
        rig.coh->release_texture(t);
        weak = ft;
    }
    rig.coh->poll();
    EXPECT_FALSE(weak.expired());
    EXPECT_EQ(rig.coh->texture_count(), 1u);
    EXPECT_EQ(peek(mem.p + 12), 0x71);  // synchronised from the kept host texture
    rig.coh->poll();
    EXPECT_TRUE(weak.expired());
    EXPECT_EQ(rig.coh->texture_count(), 0u);
    EXPECT_EQ(rig.coh->protected_page_count(), 0u);
    EXPECT_EQ(rig.coh->counters().readbacks, 1u);
}

TEST(ConsoleCoherency, MemoryFreedWhileGpuOwnedDropsTheDataUnread) {
    auto mem = std::make_unique<Mem>(64 * 1024);
    Rig rig;
    std::weak_ptr<FakeTexture> weak;
    {
        std::shared_ptr<FakeTexture> ft;
        const auto t = rig.add(mem->p, 16 * 1024, {{0, 16 * 1024}}, ft);
        ASSERT_TRUE(rig.submit_reading_all().has_value());
        rig.coh->poll();
        rig.gpu.write(*ft, 0, 0x72);
        rig.gpu.completed[rig.qa] = 1;
        rig.gpu_wrote(rig.qa, 1, t);
        rig.coh->release_texture(t);
        weak = ft;
    }
    EXPECT_FALSE(weak.expired());
    rig.coh->memory_released(reinterpret_cast<std::uintptr_t>(mem->p), mem->size);
    mem.reset();
    rig.coh->poll();
    EXPECT_TRUE(weak.expired());
    const auto c = rig.coh->counters();
    EXPECT_EQ(c.readbacks, 0u);
    EXPECT_EQ(c.readbacks_avoided, 1u);
    EXPECT_EQ(rig.coh->texture_count(), 0u);
}

TEST(ConsoleCoherency, ATextureMadeOverReleasedGpuDataGetsThatData) {
    Mem mem{64 * 1024};
    Rig rig;
    std::shared_ptr<FakeTexture> fy;
    {
        std::shared_ptr<FakeTexture> fx;
        const auto x = rig.add(mem.p, 16 * 1024, {{0, 16 * 1024}}, fx);
        ASSERT_TRUE(rig.submit_reading_all().has_value());
        rig.coh->poll();
        rig.gpu.write(*fx, 0, 0x73);
        rig.gpu.completed[rig.qa] = 1;
        rig.gpu_wrote(rig.qa, 1, x);
        rig.coh->release_texture(x);
    }
    const auto y = rig.add(mem.p, 16 * 1024, {{0, 16 * 1024}}, fy);
    ASSERT_TRUE(rig.submit_reading(y).has_value());
    rig.coh->poll();
    const auto c = rig.coh->counters();
    EXPECT_EQ(c.readbacks, 1u);
    EXPECT_EQ(c.faults, 0u);
    EXPECT_EQ(fy->bytes[100], 0x73);
    EXPECT_EQ(rig.coh->texture_count(), 1u);
}

TEST(ConsoleCoherency, PrepareCpuAccessSynchronisesWithoutAFault) {
    Mem mem{64 * 1024};
    Rig rig;
    std::shared_ptr<FakeTexture> ft;
    const auto t = rig.add(mem.p, 16 * 1024, {{0, 16 * 1024}}, ft);
    ASSERT_TRUE(rig.submit_reading_all().has_value());
    rig.coh->poll();
    rig.gpu.write(*ft, 0, 0x81);
    rig.gpu.completed[rig.qa] = 1;
    rig.gpu_wrote(rig.qa, 1, t);

    const auto addr = reinterpret_cast<std::uintptr_t>(mem.p);
    EXPECT_TRUE(rig.coh->prepare_cpu_access(addr + 32 * 1024, 4096, CpuAccess::Read));  // not texture memory
    EXPECT_EQ(rig.coh->counters().cpu_access_prepared, 0u);
    EXPECT_TRUE(rig.coh->prepare_cpu_access(addr + 100, 50, CpuAccess::Read));
    EXPECT_EQ(protection_of(mem.p), static_cast<DWORD>(PAGE_READWRITE));
    std::uint8_t copy[50]{};
    ReadProcessMemory(GetCurrentProcess(), mem.p + 100, copy, sizeof copy, nullptr);  // a kernel read
    EXPECT_EQ(copy[0], 0x81);
    auto c = rig.coh->counters();
    EXPECT_EQ(c.faults, 0u);
    EXPECT_EQ(c.readbacks, 1u);
    EXPECT_EQ(c.cpu_access_prepared, 1u);

    // A host write: synchronised, then the texture is CPU-dirty and goes up before the next dependent use.
    rig.gpu.write(*ft, 0, 0x82);
    rig.gpu_wrote(rig.qa, 1, t);
    EXPECT_TRUE(rig.coh->prepare_cpu_access(addr + 4096, 16, CpuAccess::Write));
    const std::uint8_t data[16] = {0x83};
    WriteProcessMemory(GetCurrentProcess(), mem.p + 4096, data, sizeof data, nullptr);
    EXPECT_TRUE(rig.coh->cpu_dirty(t, 0));
    ASSERT_TRUE(rig.submit_reading(t).has_value());
    c = rig.coh->counters();
    EXPECT_EQ(c.readbacks, 2u);
    EXPECT_EQ(c.uploads, 2u);
    EXPECT_EQ(ft->bytes[4096], 0x83);
    EXPECT_EQ(ft->bytes[4096 + 16], 0x82);
    EXPECT_EQ(c.faults, 0u);
}

TEST(ConsoleCoherency, WriteWatchOneHarvestFeedsTwoTexturesOnOneAllocation) {
    Mem mem{64 * 1024, MEM_WRITE_WATCH};
    ASSERT_NE(mem.p, nullptr);
    ASSERT_TRUE(WriteWatchChangeSource::can_watch(reinterpret_cast<std::uintptr_t>(mem.p), mem.size));
    Rig rig{std::make_unique<WriteWatchChangeSource>()};
    std::shared_ptr<FakeTexture> f1;
    std::shared_ptr<FakeTexture> f2;
    const auto t1 = rig.add(mem.p, 16 * 1024, {{0, 16 * 1024}}, f1);
    const auto t2 = rig.add(mem.p + 32 * 1024, 16 * 1024, {{0, 16 * 1024}}, f2);
    ASSERT_TRUE(rig.submit_reading_all().has_value());
    rig.coh->poll();
    ASSERT_TRUE(rig.submit_reading_all().has_value());
    EXPECT_EQ(rig.coh->counters().uploads, 2u);

    poke(mem.p + 33 * 1024, 0x91);
    poke(mem.p + 1024, 0x92);
    ASSERT_TRUE(rig.submit_reading(t2).has_value());  // one harvest of the allocation ...
    rig.coh->poll();
    EXPECT_EQ(rig.coh->counters().uploads, 3u);
    EXPECT_TRUE(rig.coh->cpu_dirty(t1, 0));  // ... feeds T1 too: the reset did not hide its write
    ASSERT_TRUE(rig.submit_reading(t1).has_value());
    EXPECT_EQ(rig.coh->counters().uploads, 4u);
    EXPECT_EQ(f1->bytes[1024], 0x92);
    EXPECT_EQ(f2->bytes[1024], 0x91);
}

// Every write a racing writer makes is reported by some harvest: after the writer stops and a last harvest,
// a shadow updated only from reported pages equals the memory.
void harvest_races_a_writer(CpuChangeSource& source, std::uint8_t* mem, std::size_t size) {
    const auto base = reinterpret_cast<std::uintptr_t>(mem);
    source.watch(base, size);
    std::vector<std::uint8_t> shadow(mem, mem + size);
    std::vector<std::uintptr_t> written;
    const auto take = [&] {
        written.clear();
        source.harvest(0, 0, {}, written);
        for (const std::uintptr_t p : written) {
            std::memcpy(shadow.data() + (p - base), reinterpret_cast<const void*>(p), kPage);
        }
    };
    take();
    std::atomic<bool> stop{false};
    std::thread writer([&] {
        const std::size_t pages = size / kPage;
        for (std::uint32_t x = 1; !stop.load(std::memory_order_relaxed); ++x) {
            const std::size_t page = (x * 2654435761u) % pages;
            auto* p = reinterpret_cast<volatile std::uint32_t*>(mem + page * kPage + ((x * 7u) % 1000u) * 4u);
            *p = x;
        }
    });
    for (int i = 0; i < 300; ++i) {
        take();
    }
    stop.store(true);
    writer.join();
    take();
    EXPECT_EQ(std::memcmp(shadow.data(), mem, size), 0);
    source.unwatch(base, size);
}

TEST(ConsoleCoherency, WriteWatchHarvestRacingAWriterLosesNoWrite) {
    Mem mem{256 * 1024, MEM_WRITE_WATCH};
    ASSERT_NE(mem.p, nullptr);
    WriteWatchChangeSource source;
    harvest_races_a_writer(source, mem.p, mem.size);
}

TEST(ConsoleCoherency, HashHarvestRacingAWriterLosesNoWrite) {
    Mem mem{256 * 1024};
    HashChangeSource source{[](std::span<const std::uint8_t> b) { return fnv(b); }};
    harvest_races_a_writer(source, mem.p, mem.size);
}

// ---- measurement (by name only) -------------------------------------------------------------------------

double per_call_us(std::uint8_t* p, std::size_t bytes, int iterations) {
    DWORD old = 0;
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < iterations; ++i) {
        VirtualProtect(p, bytes, PAGE_NOACCESS, &old);
        VirtualProtect(p, bytes, PAGE_READWRITE, &old);
    }
    const auto t1 = std::chrono::steady_clock::now();
    return std::chrono::duration<double, std::micro>(t1 - t0).count() / (2.0 * iterations);
}

// The same, with every page written between the toggles (untimed): the pages are in use, as a texture is.
double per_call_touched_us(std::uint8_t* p, std::size_t bytes, int iterations) {
    DWORD old = 0;
    std::chrono::steady_clock::duration spent{};
    for (int i = 0; i < iterations; ++i) {
        for (std::size_t at = 0; at < bytes; at += kPage) {
            p[at] = static_cast<std::uint8_t>(i);
        }
        const auto t0 = std::chrono::steady_clock::now();
        VirtualProtect(p, bytes, PAGE_NOACCESS, &old);
        VirtualProtect(p, bytes, PAGE_READWRITE, &old);
        spent += std::chrono::steady_clock::now() - t0;
    }
    return std::chrono::duration<double, std::micro>(spent).count() / (2.0 * iterations);
}

struct PingPong {
    double frame_us{0};
    double protect_us{0};
    double readback_us{0};
};

// One GPU-written texture per frame, touched by the CPU once: close, fault, synchronise, open.
PingPong ping_pong(std::size_t bytes, int frames) {
    Mem mem{bytes};
    Rig rig{nullptr};
    std::shared_ptr<FakeTexture> ft;
    const auto t = rig.add(mem.p, bytes, {{0, bytes}}, ft);
    (void)rig.submit_reading_all();
    rig.coh->poll();
    const auto c0 = rig.coh->counters();
    const auto t0 = std::chrono::steady_clock::now();
    for (int f = 1; f <= frames; ++f) {
        rig.gpu.completed[rig.qa] = static_cast<std::uint64_t>(f);
        rig.gpu_wrote(rig.qa, static_cast<std::uint64_t>(f), t);
        (void)peek(mem.p + 64);
    }
    const auto t1 = std::chrono::steady_clock::now();
    const auto c1 = rig.coh->counters();
    PingPong r;
    r.frame_us = std::chrono::duration<double, std::micro>(t1 - t0).count() / frames;
    r.protect_us = static_cast<double>(c1.protect_ns - c0.protect_ns) / 1000.0 / frames;
    r.readback_us = static_cast<double>(c1.readback_ns - c0.readback_ns) / 1000.0 / frames;
    return r;
}

// The cost of before_submission for a list that may read every texture (reads_all_textures, as the runtime submits)
// with N live, synchronised subresources in write-watched memory and nothing changed: whether per-list read sets
// would pay. One 4 KiB subresource per texture, one MEM_WRITE_WATCH allocation. Run with PZ_CONSOLE_BENCH=1.
TEST(ConsoleSubmissionCost, BeforeSubmissionWithNothingChanged) {
    char bench[8] = {};
    if (GetEnvironmentVariableA("PZ_CONSOLE_BENCH", bench, sizeof bench) != 1u || bench[0] != '1') {
        GTEST_SKIP() << "set PZ_CONSOLE_BENCH=1 to measure";
    }
    for (const std::size_t n : {std::size_t{2000}, std::size_t{20000}}) {
        Mem mem{n * kPage, MEM_WRITE_WATCH};
        ASSERT_NE(mem.p, nullptr);
        Rig rig{std::make_unique<WriteWatchChangeSource>()};
        std::vector<std::shared_ptr<FakeTexture>> fts(n);
        for (std::size_t i = 0; i < n; ++i) {
            (void)rig.add(mem.p + i * kPage, kPage, {{0, kPage}}, fts[i]);
        }
        ASSERT_TRUE(rig.submit_reading_all().has_value());  // every one uploaded once
        rig.coh->poll();
        ASSERT_TRUE(rig.submit_reading_all().has_value());
        const auto before = rig.coh->counters();
        constexpr int kSubmissions = 200;
        std::vector<double> us;
        us.reserve(kSubmissions);
        for (int k = 0; k < kSubmissions; ++k) {
            const auto t0 = std::chrono::steady_clock::now();
            ASSERT_TRUE(rig.submit_reading_all().has_value());
            us.push_back(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count());
        }
        const auto after = rig.coh->counters();
        EXPECT_EQ(after.uploads, before.uploads);  // nothing changed: nothing uploaded
        std::sort(us.begin(), us.end());
        double sum = 0;
        for (const double v : us) {
            sum += v;
        }
        std::printf("before_submission, %zu synchronised write-watched subresources, nothing changed: median %.1f us, "
                    "mean %.1f us, p90 %.1f us, max %.1f us (%d submissions)\n",
                    n, us[us.size() / 2], sum / static_cast<double>(us.size()), us[us.size() * 9 / 10], us.back(),
                    kSubmissions);
    }
}

TEST(ConsoleProtectionCost, Measure) {
    std::string out;
    char line[256];
    const auto run = [&](const char* label) {
        std::snprintf(line, sizeof line, "-- %s\n", label);
        out += line;
        for (const std::size_t bytes : {kPage, std::size_t{64} * 1024, std::size_t{1} << 20, std::size_t{16} << 20}) {
            Mem mem{bytes};
            const int iterations = bytes >= (std::size_t{16} << 20) ? 50 : 500;
            const double us = per_call_us(mem.p, bytes, iterations);
            const double touched = per_call_touched_us(mem.p, bytes, iterations);
            std::snprintf(line, sizeof line, "VirtualProtect %8zu KiB: %8.2f us per call (pages written between: %8.2f us)\n",
                          bytes / 1024, us, touched);
            out += line;
        }
        for (const std::size_t bytes : {std::size_t{64} * 1024, std::size_t{8} << 20}) {
            const PingPong p = ping_pong(bytes, 120);
            std::snprintf(line, sizeof line,
                          "ping-pong %6zu KiB x120 frames: %8.1f us per frame (protection %6.1f us, readback copy %8.1f us)\n",
                          bytes / 1024, p.frame_us, p.protect_us, p.readback_us);
            out += line;
        }
    };
    run("idle machine");
    {
        // Busy threads on other processors: every protection change must flush their TLBs.
        std::atomic<bool> stop{false};
        std::vector<std::thread> busy;
        std::vector<std::unique_ptr<Mem>> scratch;
        for (int i = 0; i < 3; ++i) {
            scratch.push_back(std::make_unique<Mem>(std::size_t{1} << 20));
            std::uint8_t* p = scratch.back()->p;
            busy.emplace_back([&stop, p] {
                std::uint32_t x = 0;
                while (!stop.load(std::memory_order_relaxed)) {
                    p[(x * 4099u) % (1u << 20)] = static_cast<std::uint8_t>(x);
                    ++x;
                }
            });
        }
        run("3 busy threads running");
        stop.store(true);
        for (auto& th : busy) {
            th.join();
        }
    }
    std::fputs(out.c_str(), stdout);
    FILE* f = nullptr;
    if (fopen_s(&f, PZ_PROTECTION_COST_OUT, "w") == 0 && f != nullptr) {
        std::fputs(out.c_str(), f);
        std::fclose(f);
    }
}

}  // namespace
