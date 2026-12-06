// SPDX-License-Identifier: GPL-3.0-or-later
// Coherency of title-memory textures between the title's CPU and the host GPU (console_coherency.hpp).
//
// LOCK ORDER (outermost first; a thread only ever takes locks further down this list while holding one):
//   S  the provider's per-queue submission lock (QueueObject::submit_mu, console_commands.cpp submit). Held from
//      after_submission - made BEFORE the lists run, with the value the queue signals after them - through
//      ExecuteCommandLists to that Signal, so that one queue's values reach this component in the order the queue
//      signals them and no submission on any queue finds the written subresources CPU-owned while the GPU writes
//      them. Taken only by submissions: never by a transfer callback (upload, readback, wait_fence), never on the
//      fault path, never by a holder of vm. Between after_submission and the Signal its holder takes only the
//      provider's title_state_mu (a leaf whose holders never wait for C, vm, X or a fault, and touch no title
//      memory), so a fault waiting for that value (wait_fence, no lock) waits for GPU progress and that bounded
//      step only. after_submission waits for C and, with C released, for vm (claims): neither holder waits for S.
//   P  the provider's locks (device lock, upload lock, ...). The provider may hold them when it calls
//      register_texture / release_texture / note_cpu_write / after_submission / poll (none of these calls a
//      transfer callback). It must not hold a lock that its upload / readback / wait_fence callbacks take when
//      it calls before_submission / prepare_cpu_access / memory_released (these run callbacks).
//   R  g_registry (SRW): the process-wide list of instances. Taken shared by the fault handler only to find
//      the instance and pin it (in_flight), released before anything else; exclusive only at construction and
//      destruction.
//   C  Impl::mu (SRW, exclusive) with its condition variable: the component lock. It is NEVER held across a
//      transfer callback except completed_fence (lock-free by contract), never across a fence wait, and the
//      only title memory touched under it is (a) pages verified not no-access (CPU change sources read them;
//      protections only change under C, so they cannot close meanwhile) and (b) VirtualProtect calls.
//   T  CoherencyTracker shard mutexes, then the RetirementManager mutex (leaves; only taken inside their
//      calls, made under C). RetirementManager::poll invokes reclaim callbacks on this thread with C held and
//      outside its own mutex; they touch component state only.
//   G  the gate's host-view cache lock (console_memory_gate.cpp), taken by release_host_view under C: it guards
//      container operations and the unmapping of host views only (a host view is MAPPED with no lock held).
//   cm the runtime's claim / view leaf lock (private_win32.cpp): unclaim_guest_memory, guest_memory_views of
//      physical pages and unmap_guest_host_view take it alone; under it the runtime only changes its maps and
//      calls ::VirtualQuery / ::VirtualProtect / ::UnmapViewOfFile on pages or host views, never reads or writes
//      title memory and takes no other lock. So C -> G -> cm and C -> cm.
//   X  the provider's readback lock, taken by the readback callback with no component lock held. By contract
//      it is never held while touching title memory nor while calling this component. The callback may also
//      wait for a fence of a queue that used the subresource after the component looked, as wait_fence does: with
//      no lock held, X released.
//   vm the runtime's memory lock (private_win32.cpp), taken by claim_guest_memory, guest_memory_backing,
//      guest_memory_views of private memory and map_guest_host_view (BackingResolver backing_of / views_of /
//      host_view / claim). It is NOT below C: those are called only with no component lock held (register_texture
//      resolves before it locks, after_submission and memory_mapped release C around the claim), and never from
//      the fault path.
//
// WHY vm IS NOT TAKEN UNDER C (option b; option a - vm under C - was rejected). Threads holding vm touch title
// memory: the guest VirtualQuery of physical pages writes the title's MEMORY_BASIC_INFORMATION, the
// physical-page allocate / map / free calls read and write the title's page arrays, and other vm / m holders
// write title out-parameters; any of those can fault on a page this component closed, and the fault path then
// needs C. A thread waiting for vm under C would deadlock with it. So C only ever waits for cm-level leaves,
// whose holders never touch title memory, and vm is taken with C released: a claim is made between two lock
// holds, the view marked Claiming meanwhile (ClaimState) so that the claimer finishes it and a concurrent
// protection change is detected, never lost. The fault path never waits for a claimer.
//
// WHY THE FAULT PATH CANNOT DEADLOCK. A faulting thread F (possibly a submitting thread holding provider
// locks P) runs the handler: it takes R shared briefly, then C. Whoever holds C releases it in bounded time:
// under C nothing waits for another lock but T (leaves), touches no-access memory, or calls a blocking
// callback. If the page is being synchronised by thread S, F sleeps on the condition variable (C released);
// S runs wait_fence (GPU progress, no CPU lock; for a value whose Signal is not issued yet, also the
// submitting thread's bounded step to it, which takes title_state_mu only - lock S above) and readback (lock
// X only) with no component lock, so S finishes regardless of which P locks F holds, then retakes C and wakes
// F. F synchronising itself does the same: it takes X only, never P, so the locks F already holds are
// irrelevant. Self-waits are refused: a fault
// on a thread that owns C (Impl::owner) or that is inside a synchronisation (t_sync_depth) is not handled
// (the access fails as a plain access violation instead of hanging).
// Heap allocation on the fault path is safe for the same reason: the faulting thread holds the process heap
// lock only inside heap code, which never touches title texture memory.
//
// RESIDUAL WINDOWS OF THE CLAIMS (kept, because closing them would need a claim - vm - under C, or the fault path
// waiting for a claimer, or a core change; each is pinned by a test in console_coherency_tests.cpp). In all of
// them the bytes the title reads are right; what differs is the protection the title's own VirtualQuery /
// VirtualProtect see, or keep:
//   (a) A stalled write that completes closes its pages from poll_locked (close_completed_stalls), which runs on
//       the fault path and under callers that cannot release C: they close as without claims (saved_protection),
//       so the title sees PAGE_NOACCESS from that poll until the next access reads the write back and gives the
//       protection back (PagesClosedWhenAStalledWriteCompletesAreNotClaimed). The same holds for the transient
//       close of a stalled subresource inside a synchronisation (unstall), which reopens the pages at once.
//   (b) A Claiming view closed meanwhile by another thread (another queue's after_submission, a stall completing,
//       a synchronisation) is closed as without claims and marked disturbed; its claimer ends the claim again
//       (finish_claims) and leaves the view protected as without claims: the title sees PAGE_NOACCESS from that
//       close until the pages open again (AnotherQueueClosingAPageWhileItIsBeingClaimedIsNeverLost). Making
//       other closers wait for a Claiming view would let a claimer's own call path (or a fault under it) wait on
//       itself.
//   (c) Not a window: a claim whose view was released (the runtime ends its claims with the memory) and claimed
//       again by a newer claim before the first finished is skipped by serial (finish_claims, apply_claims): it
//       neither ends nor changes the newer claim, and a claim the runtime made for a view gone meanwhile is ended
//       (`gone`) (AStaleClaimOfAViewReleasedAndClaimedAgainIsSkipped).
//   (d) When the runtime cannot end a claim (unclaim_guest_memory out of memory splitting its claim run), the
//       pages are made read-write rather than left no-access (unclaim_run): the title's own protection is lost
//       for them and the runtime keeps a claim record until the memory goes
//       (AnUnclaimTheRuntimeCannotMakeLeavesThePagesReadWrite). Closing it needs the core to end a claim without
//       allocating.

#include "console_coherency.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <expected>
#include <iterator>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace pz::abi::console_gpu {

namespace {

using memory::FenceDependency;
using memory::ResourceOwnership;
using platform::vm::PageAccess;

constexpr std::uintptr_t kPageMask = static_cast<std::uintptr_t>(kCoherencyPage - 1u);

thread_local int t_sync_depth = 0;

std::uint64_t now_ns() noexcept {
    static const std::int64_t freq = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();
    LARGE_INTEGER c{};
    QueryPerformanceCounter(&c);
    return static_cast<std::uint64_t>(c.QuadPart / freq) * 1000000000ull +
           static_cast<std::uint64_t>(c.QuadPart % freq) * 1000000000ull / static_cast<std::uint64_t>(freq);
}

struct BackingHash {
    std::size_t operator()(const BackingPage& p) const noexcept {
        return std::hash<std::uint64_t>{}(p.backing * 0x9E3779B97F4A7C15ull ^ p.offset);
    }
};

// Calls fn over [first, first + bytes) of contiguous runs of page addresses (sorted, deduplicated).
template <typename Fn>
void for_runs(std::vector<std::uintptr_t>& pages, Fn&& fn) {
    std::sort(pages.begin(), pages.end());
    pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
    std::size_t i = 0;
    while (i < pages.size()) {
        std::size_t j = i + 1;
        while (j < pages.size() && pages[j] == pages[j - 1] + kCoherencyPage) {
            ++j;
        }
        fn(pages[i], static_cast<std::uint64_t>(j - i) * kCoherencyPage);
        i = j;
    }
}

std::uint64_t call_hash(const HashChangeSource::HashFn* fn, const std::uint8_t* page) {
    return (*fn)(std::span<const std::uint8_t>{page, static_cast<std::size_t>(kCoherencyPage)});
}

// A page the title freed behind our back must not crash the hash: an access violation is caught here (the
// component's handler declines it first: this thread owns the component lock).
bool guarded_hash(const HashChangeSource::HashFn* fn, const std::uint8_t* page, std::uint64_t* out) noexcept {
    __try {
        *out = call_hash(fn, page);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER
                                                                  : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

core::Error error(core::ErrorCategory category, const char* what) {
    return core::Error::make(category, what);
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------
// Backing resolver and CPU change sources
// ---------------------------------------------------------------------------------------------------------

BackingResolver private_memory_resolver() {
    BackingResolver r;
    r.backing_of = [](std::uintptr_t page, BackingPage& out) {
        out = BackingPage{0, page};
        return true;
    };
    r.views_of = [](const BackingPage& page, std::vector<std::uintptr_t>& views) {
        views.push_back(static_cast<std::uintptr_t>(page.offset));
    };
    return r;
}

struct WriteWatchChangeSource::State {
    struct Entry {
        std::uint32_t refs{0};
        std::uintptr_t allocation{0};
    };
    std::map<std::uintptr_t, Entry> pages;
    std::vector<void*> buffer;

    // Runs of watched pages in [lo, hi) lying in one allocation.
    template <typename Fn>
    void runs(std::uintptr_t lo, std::uintptr_t hi, Fn&& fn) {
        auto it = pages.lower_bound(lo);
        while (it != pages.end() && it->first < hi) {
            const std::uintptr_t start = it->first;
            const std::uintptr_t allocation = it->second.allocation;
            std::uintptr_t next = start + kCoherencyPage;
            ++it;
            while (it != pages.end() && it->first == next && it->first < hi && it->second.allocation == allocation) {
                next += kCoherencyPage;
                ++it;
            }
            fn(start, static_cast<std::uint64_t>(next - start));
        }
    }
};

WriteWatchChangeSource::WriteWatchChangeSource() : state_(std::make_unique<State>()) {}
WriteWatchChangeSource::~WriteWatchChangeSource() = default;

bool WriteWatchChangeSource::can_watch(std::uintptr_t address, std::uint64_t size) noexcept {
    void* one[1]{};
    ULONG_PTR count = 1;
    DWORD granularity = 0;
    return GetWriteWatch(0, reinterpret_cast<void*>(address), static_cast<SIZE_T>(size), one, &count,
                         &granularity) == 0;
}

void WriteWatchChangeSource::watch(std::uintptr_t address, std::uint64_t size) {
    for (std::uintptr_t p = address & ~kPageMask; p < address + size; p += kCoherencyPage) {
        auto& e = state_->pages[p];
        if (e.refs++ == 0) {
            MEMORY_BASIC_INFORMATION mbi{};
            e.allocation = VirtualQuery(reinterpret_cast<void*>(p), &mbi, sizeof mbi) != 0
                               ? reinterpret_cast<std::uintptr_t>(mbi.AllocationBase)
                               : p;
        }
    }
}

void WriteWatchChangeSource::unwatch(std::uintptr_t address, std::uint64_t size) {
    for (std::uintptr_t p = address & ~kPageMask; p < address + size; p += kCoherencyPage) {
        const auto it = state_->pages.find(p);
        if (it != state_->pages.end() && --it->second.refs == 0) {
            state_->pages.erase(it);
        }
    }
}

void WriteWatchChangeSource::harvest(std::uintptr_t address, std::uint64_t size,
                                     const std::function<bool(std::uintptr_t)>& /*readable*/,
                                     std::vector<std::uintptr_t>& written) {
    const std::uintptr_t lo = size == 0 ? 0 : (address & ~kPageMask);
    const std::uintptr_t hi = size == 0 ? UINTPTR_MAX : address + size;
    state_->runs(lo, hi, [&](std::uintptr_t start, std::uint64_t bytes) {
        const auto n = static_cast<std::size_t>(bytes / kCoherencyPage);
        if (state_->buffer.size() < n) {
            state_->buffer.resize(n);
        }
        ULONG_PTR count = n;
        DWORD granularity = 0;
        // One harvest-and-reset of the run: the reset is the kernel's, atomic with respect to writers.
        if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, reinterpret_cast<void*>(start), static_cast<SIZE_T>(bytes),
                          state_->buffer.data(), &count, &granularity) == 0) {
            for (ULONG_PTR k = 0; k < count; ++k) {
                written.push_back(reinterpret_cast<std::uintptr_t>(state_->buffer[k]) & ~kPageMask);
            }
        }
    });
}

void WriteWatchChangeSource::rebaseline(std::uintptr_t address, std::uint64_t size,
                                        const PageContents& /*contents*/) {
    state_->runs(address & ~kPageMask, address + size, [](std::uintptr_t start, std::uint64_t bytes) {
        (void)ResetWriteWatch(reinterpret_cast<void*>(start), static_cast<SIZE_T>(bytes));
    });
}

struct HashChangeSource::State {
    struct Entry {
        std::uint32_t refs{0};
        bool valid{false};
        std::uint64_t hash{0};
    };
    HashFn hash;
    std::map<std::uintptr_t, Entry> pages;
};

HashChangeSource::HashChangeSource(HashFn hash) : state_(std::make_unique<State>()) {
    state_->hash = std::move(hash);
}
HashChangeSource::~HashChangeSource() = default;

void HashChangeSource::watch(std::uintptr_t address, std::uint64_t size) {
    for (std::uintptr_t p = address & ~kPageMask; p < address + size; p += kCoherencyPage) {
        auto& e = state_->pages[p];
        if (e.refs++ == 0) {
            // A page is first watched while no GPU-owned data lies on it: it is readable.
            e.valid = guarded_hash(&state_->hash, reinterpret_cast<const std::uint8_t*>(p), &e.hash);
        }
    }
}

void HashChangeSource::unwatch(std::uintptr_t address, std::uint64_t size) {
    for (std::uintptr_t p = address & ~kPageMask; p < address + size; p += kCoherencyPage) {
        const auto it = state_->pages.find(p);
        if (it != state_->pages.end() && --it->second.refs == 0) {
            state_->pages.erase(it);
        }
    }
}

void HashChangeSource::harvest(std::uintptr_t address, std::uint64_t size,
                               const std::function<bool(std::uintptr_t)>& readable,
                               std::vector<std::uintptr_t>& written) {
    const std::uintptr_t lo = size == 0 ? 0 : (address & ~kPageMask);
    const std::uintptr_t hi = size == 0 ? UINTPTR_MAX : address + size;
    for (auto it = state_->pages.lower_bound(lo); it != state_->pages.end() && it->first < hi; ++it) {
        if (readable && !readable(it->first)) {
            continue;  // no-access now: its CPU contents cannot have changed since it closed
        }
        std::uint64_t h = 0;
        if (!guarded_hash(&state_->hash, reinterpret_cast<const std::uint8_t*>(it->first), &h)) {
            continue;
        }
        if (!it->second.valid || h != it->second.hash) {
            it->second.valid = true;
            it->second.hash = h;
            written.push_back(it->first);
        }
    }
}

void HashChangeSource::rebaseline(std::uintptr_t address, std::uint64_t size, const PageContents& contents) {
    for (auto it = state_->pages.lower_bound(address & ~kPageMask);
         it != state_->pages.end() && it->first < address + size; ++it) {
        const std::uint8_t* bytes = contents ? contents(it->first) : reinterpret_cast<const std::uint8_t*>(it->first);
        it->second.valid = bytes != nullptr && guarded_hash(&state_->hash, bytes, &it->second.hash);
    }
}

namespace {

// Write watch where the memory was reserved for it, else the hash; decided per range when first watched.
class AutoChangeSource final : public CpuChangeSource {
public:
    explicit AutoChangeSource(HashChangeSource::HashFn hash) : hash_(std::move(hash)) {}

    void watch(std::uintptr_t address, std::uint64_t size) override {
        const bool ww = WriteWatchChangeSource::can_watch(address, size);
        for (std::uintptr_t p = address & ~kPageMask; p < address + size; p += kCoherencyPage) {
            auto& e = routes_[p];
            if (e.refs++ == 0) {
                e.write_watch = ww;
                ++(ww ? write_watched_ : hashed_);
            }
            if (e.write_watch) {
                ww_.watch(p, kCoherencyPage);
            } else {
                hash_.watch(p, kCoherencyPage);
            }
        }
    }
    void unwatch(std::uintptr_t address, std::uint64_t size) override {
        for (std::uintptr_t p = address & ~kPageMask; p < address + size; p += kCoherencyPage) {
            const auto it = routes_.find(p);
            if (it == routes_.end()) {
                continue;
            }
            if (it->second.write_watch) {
                ww_.unwatch(p, kCoherencyPage);
            } else {
                hash_.unwatch(p, kCoherencyPage);
            }
            if (--it->second.refs == 0) {
                routes_.erase(it);
            }
        }
    }
    void harvest(std::uintptr_t address, std::uint64_t size, const std::function<bool(std::uintptr_t)>& readable,
                 std::vector<std::uintptr_t>& written) override {
        ww_.harvest(address, size, readable, written);
        hash_.harvest(address, size, readable, written);
    }
    void rebaseline(std::uintptr_t address, std::uint64_t size, const PageContents& contents) override {
        ww_.rebaseline(address, size, contents);
        hash_.rebaseline(address, size, contents);
    }
    void watch_routes(std::uint64_t& write_watched, std::uint64_t& hashed) const noexcept override {
        write_watched = write_watched_;
        hashed = hashed_;
    }

private:
    struct Route {
        std::uint32_t refs{0};
        bool write_watch{false};
    };
    WriteWatchChangeSource ww_;
    HashChangeSource hash_;
    std::map<std::uintptr_t, Route> routes_;
    std::uint64_t write_watched_{0};
    std::uint64_t hashed_{0};
};

}  // namespace

std::unique_ptr<CpuChangeSource> make_change_source(HashChangeSource::HashFn hash) {
    return std::make_unique<AutoChangeSource>(std::move(hash));
}

// ---------------------------------------------------------------------------------------------------------
// The component
// ---------------------------------------------------------------------------------------------------------

namespace {

class QueueTimelines final : public memory::ITimelineProvider {
public:
    QueueTimelines(const CoherencyTransfers* transfers, const std::atomic<std::uint32_t>* queues) noexcept
        : transfers_(transfers), queues_(queues) {}

    core::Result<std::uint64_t> completed_epoch(memory::CompletionDomainId domain) const noexcept override {
        if (!domain.is_valid() || domain.value() > queues_->load(std::memory_order_acquire)) {
            return std::unexpected(error(core::ErrorCategory::InvalidArgument, "unknown coherency queue"));
        }
        try {
            return transfers_->completed_fence(domain.value());
        } catch (...) {
            return std::unexpected(error(core::ErrorCategory::InvalidState, "completed_fence failed"));
        }
    }

private:
    const CoherencyTransfers* transfers_;
    const std::atomic<std::uint32_t>* queues_;
};

struct SubRef {
    CoherencyTexture texture{0};
    std::uint32_t sub{0};
    friend bool operator==(const SubRef&, const SubRef&) = default;
};

// The piece of a subresource that lies in one page of the texture's view.
struct Segment {
    std::uintptr_t va{0};
    std::uint32_t size{0};
    std::uint32_t in_page{0};
    BackingPage backing{};
};

struct Sub {
    memory::PhysicalAllocationId id{};
    std::uint64_t offset{0};
    std::uint64_t size{0};
    std::vector<Segment> segs;
    std::vector<FenceDependency> gpu_fences;  // the latest GPU write per queue since the CPU last owned it
    std::uint64_t write_serial{0};
    std::uint64_t cpu_serial{0};
    std::uint64_t upload_serial{0};  // the cpu_serial the latest upload carried
    std::uint64_t upload_fence{0};   // the latest upload's fence while it is pending, else 0
    std::uint64_t visit{0};
    bool cpu_dirty{true};
    bool gpu_owned{false};
    bool uploading{false};
    bool syncing{false};
    bool deferred_write{false};
    bool stalled{false};  // GPU-owned, its write stalled behind a CPU-signalled wait: its pages are open
};

struct Texture {
    std::uintptr_t address{0};
    std::uint64_t span{0};
    bool gpu_writable{false};
    std::shared_ptr<void> host;
    std::vector<Sub> subs;
    bool released{false};
    bool memory_gone{false};
    bool retiring{false};
    std::uint32_t unreclaimed{0};
};

struct Page {
    std::uint32_t refs{0};       // segments of registered subresources on it
    std::uint32_t gpu_owned{0};  // segments of GPU-owned subresources on it
    std::uint32_t stalled{0};    // ... of those, segments of stalled ones (Sub::stalled)
    bool closed{false};          // every view no-access
    bool writable{false};        // every view made writable for a readback (its own protection remembered)
    bool syncing{false};
    DWORD sync_owner{0};
    std::vector<std::uintptr_t> views;
    std::uint8_t* host_view{nullptr};
    std::vector<SubRef> subs;
};

struct PendingUpload {
    SubRef ref;
    std::uint64_t transfer{0};
    std::uint64_t fence{0};
    std::uint64_t serial{0};
};

struct ProtectBatch {
    std::vector<std::uintptr_t> close;     // no-access (each page's protection remembered first)
    std::vector<std::uintptr_t> open;      // back to the remembered protection
    std::vector<std::uintptr_t> writable;  // read-write for a readback (the remembered protection kept)
};

}  // namespace

struct ConsoleCoherency::Impl {
    Impl(CoherencyTransfers t, std::unique_ptr<CpuChangeSource> c, BackingResolver r)
        : transfers(std::move(t)),
          changes(std::move(c)),
          resolver(std::move(r)),
          timelines(std::make_shared<QueueTimelines>(&transfers, &queues)),
          retirement(timelines),
          tracker(retirement) {}

    CoherencyTransfers transfers;
    std::unique_ptr<CpuChangeSource> changes;
    BackingResolver resolver;
    std::atomic<std::uint32_t> queues{0};
    CoherencyQueue upload_queue{0};
    std::shared_ptr<QueueTimelines> timelines;
    memory::RetirementManager retirement;
    memory::CoherencyTracker tracker;

    SRWLOCK mu = SRWLOCK_INIT;
    CONDITION_VARIABLE cv = CONDITION_VARIABLE_INIT;
    std::atomic<DWORD> owner{0};

    std::unordered_map<CoherencyTexture, Texture> textures;
    std::unordered_map<BackingPage, Page, BackingHash> pages;
    std::unordered_map<std::uintptr_t, BackingPage> views;  // every view page of every known backing page
    std::vector<PendingUpload> pending_uploads;
    std::vector<SubRef> stalled_subs;  // Sub::stalled: closed again once their writes completed (poll)
    // The protection of each closed (or readback-writable) view page before this component changed it - the
    // view pages it protects itself (no claims, or the runtime refused the claim).
    std::unordered_map<std::uintptr_t, DWORD> saved_protection;
    // With claims (BackingResolver::claim / unclaim): the claim state of each view page that has one. Absent
    // and not in saved_protection: the view is open with the title's own protection. Claiming: a claim is being
    // made (after_submission / memory_mapped, outside the lock; the claim takes the protection it finds as the
    // title's); its claimer finishes it under the lock (finish_claims, apply_claims). A protection change another
    // thread makes to a Claiming view meanwhile (a close from another queue's submission, a stall completing, a
    // fault's synchronisation) is made the way it is without claims and marks the view `disturbed`: its claim
    // may have taken the host's protection as the title's, so the claimer ends it again and sets what the page
    // needs. Claimed: the runtime keeps the title's protection; this component sets the host's (no-access);
    // unclaim gives the title's back. Refused: the runtime does not know the memory: protected as without
    // claims, through saved_protection.
    enum class ViewClaim : std::uint8_t { Claiming, Claimed, Refused };
    struct ClaimState {
        ViewClaim state{ViewClaim::Claiming};
        bool disturbed{false};
        std::uint64_t serial{0};  // of the claim that made it (a view released and claimed again is another)
    };
    struct ClaimTicket {
        std::uintptr_t view{0};
        std::uint64_t serial{0};
        bool ok{false};
    };
    std::unordered_map<std::uintptr_t, ClaimState> claims;
    std::uint64_t next_claim{0};
    // Claimed views close_pages made no-access while after_submission collects them (apply_claims skips them).
    std::unordered_set<std::uintptr_t> just_closed;
    bool collect_closed{false};
    // Changed by memory_released / memory_mapped: a resolution made outside the lock before it may be stale.
    std::atomic<std::uint64_t> layout_epoch{0};
    std::vector<BackingPage> orphan_pages;  // released GPU-owned data another texture was made over
    std::vector<std::shared_ptr<void>> drops;
    std::vector<std::uintptr_t> scratch_written;
    CoherencyTexture next_texture{0};
    std::uint64_t next_id{0};
    std::uint64_t visit_stamp{0};
    ConsoleCoherencyCounters c{};

    std::atomic<std::uintptr_t> lo{UINTPTR_MAX};
    std::atomic<std::uintptr_t> hi{0};
    std::atomic<std::uint32_t> in_flight{0};
    bool registered{false};

    class Lock {
    public:
        explicit Lock(Impl& im) noexcept : im_(im) { acquire(); }
        ~Lock() {
            if (held_) {
                release();
            }
        }
        Lock(const Lock&) = delete;
        Lock& operator=(const Lock&) = delete;
        void acquire() noexcept {
            AcquireSRWLockExclusive(&im_.mu);
            im_.owner.store(GetCurrentThreadId(), std::memory_order_relaxed);
            held_ = true;
        }
        // Objects the component let go are destroyed after the lock is released.
        void release() noexcept {
            std::vector<std::shared_ptr<void>> drop;
            drop.swap(im_.drops);
            im_.owner.store(0, std::memory_order_relaxed);
            held_ = false;
            ReleaseSRWLockExclusive(&im_.mu);
        }
        void wait() noexcept {
            im_.owner.store(0, std::memory_order_relaxed);
            SleepConditionVariableSRW(&im_.cv, &im_.mu, INFINITE, 0);
            im_.owner.store(GetCurrentThreadId(), std::memory_order_relaxed);
        }

    private:
        Impl& im_;
        bool held_{false};
    };

    Texture* find_texture(CoherencyTexture h) {
        const auto it = textures.find(h);
        return it == textures.end() ? nullptr : &it->second;
    }
    Sub* find_sub(SubRef r) {
        Texture* t = find_texture(r.texture);
        return t == nullptr || r.sub >= t->subs.size() ? nullptr : &t->subs[r.sub];
    }
    Page* find_page(const BackingPage& bp) {
        const auto it = pages.find(bp);
        return it == pages.end() ? nullptr : &it->second;
    }
    Page* page_of_view(std::uintptr_t view) {
        const auto v = views.find(view);
        return v == views.end() ? nullptr : find_page(v->second);
    }
    bool with_claims() const { return resolver.claim && resolver.unclaim; }
    bool claimed(std::uintptr_t view) const {
        const auto it = claims.find(view);
        return it != claims.end() && it->second.state != ViewClaim::Refused;
    }
    void widen(std::uintptr_t view) {
        std::uintptr_t cur = lo.load();
        while (view < cur && !lo.compare_exchange_weak(cur, view)) {
        }
        cur = hi.load();
        while (view + kCoherencyPage > cur && !hi.compare_exchange_weak(cur, view + kCoherencyPage)) {
        }
    }

    // Ends the claim of [start, start + bytes) (lock held): the runtime gives the pages the protection the title
    // sees. False if the runtime could not (out of memory; nothing changed).
    bool unclaim_raw(std::uintptr_t start, std::uint64_t bytes) {
        ++c.protection_changes;
        try {
            return resolver.unclaim(start, bytes);
        } catch (...) {
            return false;
        }
    }
    // ... and when it cannot, the pages are made read-write rather than left no-access.
    void unclaim_run(std::uintptr_t start, std::uint64_t bytes) {
        const std::uint64_t t0 = now_ns();
        if (!unclaim_raw(start, bytes)) {
            protect(start, bytes, PAGE_READWRITE);
        }
        c.protect_ns += now_ns() - t0;
    }

    // --- protection -------------------------------------------------------------------------------------

    void set_closed(Page& p, bool closed, ProtectBatch& b) {
        p.closed = closed;
        p.writable = false;
        auto& to = closed ? b.close : b.open;
        to.insert(to.end(), p.views.begin(), p.views.end());
    }

    // Read-write for a readback written through the title's views; settle() gives the remembered protection
    // back (or closes the page again).
    void set_writable(Page& p, ProtectBatch& b) {
        p.closed = false;
        p.writable = true;
        b.writable.insert(b.writable.end(), p.views.begin(), p.views.end());
    }

    static bool writable_protection(DWORD protection) {
        constexpr DWORD kWritable = PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_WRITECOPY;
        return (protection & kWritable) != 0 && (protection & PAGE_GUARD) == 0;
    }

    // Whether every view of the page gets a writable protection back when it opens. A claimed view's is the
    // runtime's to give (writable_pages ends the claim and looks).
    bool restores_writable(const Page& p) const {
        for (const std::uintptr_t v : p.views) {
            const auto it = saved_protection.find(v);
            if ((it != saved_protection.end() && !writable_protection(it->second)) || claimed(v)) {
                return false;
            }
        }
        return true;
    }

    // A page is closed exactly while it holds GPU-owned data that is not stalled and no synchronisation runs on
    // it (a synchronisation settles its pages when it ends).
    void settle(Page& p, ProtectBatch& b) {
        if (p.syncing) {
            return;
        }
        const bool want = p.gpu_owned > p.stalled;
        if (want && !p.closed) {
            set_closed(p, true, b);
        } else if (!want && (p.closed || p.writable)) {
            set_closed(p, false, b);
        }
    }

    void protect(std::uintptr_t start, std::uint64_t bytes, DWORD protection) {
        DWORD old = 0;
        ++c.protection_changes;
        if (VirtualProtect(reinterpret_cast<void*>(start), static_cast<SIZE_T>(bytes), protection, &old) == 0) {
            // A run across two allocations (two adjacent views of physical pages, say): one call per allocation.
            const std::uintptr_t end = start + bytes;
            for (std::uintptr_t p = start; p < end;) {
                MEMORY_BASIC_INFORMATION mbi{};
                std::uintptr_t stop = p + kCoherencyPage;
                if (VirtualQuery(reinterpret_cast<void*>(p), &mbi, sizeof mbi) != 0) {
                    stop = std::max(stop, reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize);
                    MEMORY_BASIC_INFORMATION next{};
                    while (stop < end && VirtualQuery(reinterpret_cast<void*>(stop), &next, sizeof next) != 0 &&
                           next.AllocationBase == mbi.AllocationBase) {
                        stop = reinterpret_cast<std::uintptr_t>(next.BaseAddress) + next.RegionSize;
                    }
                }
                stop = std::min(stop, end);
                ++c.protection_changes;
                (void)VirtualProtect(reinterpret_cast<void*>(p), static_cast<SIZE_T>(stop - p), protection, &old);
                p = stop;
            }
        }
    }

    // Claimed views leave `list` (their claim state handled); the rest are protected as without claims.
    // close: Claimed views go no-access (the runtime keeps the title's protection). restore: their claim ends
    // (the title's protection comes back). writable: their claim ends; those whose own protection does not let a
    // readback write stay in `list` with it remembered. Claiming views are handled as without claims and marked
    // disturbed (restore keeps their remembered protection for the claimer).
    enum class Change : std::uint8_t { Close, Restore, Writable };
    void claimed_views(std::vector<std::uintptr_t>& list, Change change) {
        if (claims.empty()) {
            return;
        }
        std::vector<std::uintptr_t> done;
        std::erase_if(list, [&](std::uintptr_t v) {
            const auto it = claims.find(v);
            if (it == claims.end() || it->second.state == ViewClaim::Refused) {
                return false;
            }
            if (it->second.state == ViewClaim::Claiming) {
                it->second.disturbed = true;
                if (change == Change::Restore) {
                    const auto saved = saved_protection.find(v);
                    if (saved != saved_protection.end()) {
                        protect(v, kCoherencyPage, saved->second);
                    }
                    return true;
                }
                return false;
            }
            done.push_back(v);
            if (change != Change::Close) {
                claims.erase(it);
            } else if (collect_closed) {
                just_closed.insert(v);
            }
            return true;
        });
        if (done.empty()) {
            return;
        }
        if (change == Change::Close) {
            for_runs(done, [&](std::uintptr_t start, std::uint64_t bytes) {
                const std::uint64_t t0 = now_ns();
                protect(start, bytes, PAGE_NOACCESS);
                c.protect_ns += now_ns() - t0;
            });
            return;
        }
        for_runs(done, [&](std::uintptr_t start, std::uint64_t bytes) { unclaim_run(start, bytes); });
        if (change == Change::Writable) {
            for (const std::uintptr_t v : done) {
                MEMORY_BASIC_INFORMATION mbi{};
                if (VirtualQuery(reinterpret_cast<void*>(v), &mbi, sizeof mbi) != 0 && mbi.State == MEM_COMMIT &&
                    !writable_protection(mbi.Protect)) {
                    saved_protection.try_emplace(v, mbi.Protect);
                    list.push_back(v);
                }
            }
        }
    }

    // No-access, each page's current protection remembered first (unless one is remembered already: a page
    // made writable for a readback keeps the protection it had before).
    void close_pages(std::vector<std::uintptr_t>& list) {
        claimed_views(list, Change::Close);
        for_runs(list, [&](std::uintptr_t start, std::uint64_t bytes) {
            const std::uint64_t t0 = now_ns();
            const std::uintptr_t end = start + bytes;
            for (std::uintptr_t a = start; a < end;) {
                MEMORY_BASIC_INFORMATION mbi{};
                std::uintptr_t stop = a + kCoherencyPage;
                DWORD protection = PAGE_READWRITE;
                if (VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof mbi) != 0) {
                    stop = std::min<std::uintptr_t>(end, reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize);
                    if (mbi.State == MEM_COMMIT && mbi.Protect != 0) {
                        protection = mbi.Protect;
                    }
                }
                for (; a < stop; a += kCoherencyPage) {
                    saved_protection.try_emplace(a, protection);
                }
            }
            protect(start, bytes, PAGE_NOACCESS);
            c.protect_ns += now_ns() - t0;
        });
        list.clear();
    }

    // Back to the remembered protection, in runs of pages that had the same one.
    void restore_pages(std::vector<std::uintptr_t>& list) {
        claimed_views(list, Change::Restore);
        if (with_claims()) {
            // With claims an open view has no remembered protection: it has the title's already.
            std::erase_if(list, [this](std::uintptr_t v) { return !saved_protection.contains(v); });
        }
        std::sort(list.begin(), list.end());
        list.erase(std::unique(list.begin(), list.end()), list.end());
        const auto remembered = [this](std::uintptr_t page) {
            const auto it = saved_protection.find(page);
            return it == saved_protection.end() ? static_cast<DWORD>(PAGE_READWRITE) : it->second;
        };
        std::size_t i = 0;
        while (i < list.size()) {
            const DWORD protection = remembered(list[i]);
            std::size_t j = i + 1;
            while (j < list.size() && list[j] == list[j - 1] + kCoherencyPage && remembered(list[j]) == protection) {
                ++j;
            }
            const std::uint64_t t0 = now_ns();
            protect(list[i], static_cast<std::uint64_t>(j - i) * kCoherencyPage, protection);
            c.protect_ns += now_ns() - t0;
            for (std::size_t k = i; k < j; ++k) {
                saved_protection.erase(list[k]);
            }
            i = j;
        }
        list.clear();
    }

    void writable_pages(std::vector<std::uintptr_t>& list) {
        claimed_views(list, Change::Writable);
        for_runs(list, [&](std::uintptr_t start, std::uint64_t bytes) {
            const std::uint64_t t0 = now_ns();
            protect(start, bytes, PAGE_READWRITE);
            c.protect_ns += now_ns() - t0;
        });
        list.clear();
    }

    void flush(ProtectBatch& b) {
        writable_pages(b.writable);
        restore_pages(b.open);
        close_pages(b.close);
    }

    // --- stalled writes ---------------------------------------------------------------------------------

    bool writes_complete(const Sub& s) const {
        for (const FenceDependency& f : s.gpu_fences) {
            if (transfers.completed_fence(f.domain.value()) < f.required_epoch) {
                return false;
            }
        }
        return true;
    }

    void stall(SubRef r, Sub& s) {
        if (s.stalled) {
            return;
        }
        s.stalled = true;
        stalled_subs.push_back(r);
        for (const Segment& seg : s.segs) {
            if (Page* p = find_page(seg.backing); p != nullptr) {
                ++p->stalled;
            }
        }
    }

    void unstall(SubRef r, Sub& s, ProtectBatch& b) {
        if (!s.stalled) {
            return;
        }
        s.stalled = false;
        std::erase(stalled_subs, r);
        for (const Segment& seg : s.segs) {
            if (Page* p = find_page(seg.backing); p != nullptr) {
                --p->stalled;
                settle(*p, b);
            }
        }
    }

    // The backing pages where GPU-owned data of another subresource (an alias: another texture over the same
    // memory, or a view of the same physical pages) overlaps the bytes of `s`. Stalled data has not been
    // written yet: the memory still holds what `s` was given. `busy`: such data is being synchronised now.
    bool aliased_gpu_data(SubRef r, const Sub& s, std::vector<BackingPage>& out, bool& busy) {
        bool found = false;
        for (const Segment& seg : s.segs) {
            const Page* p = find_page(seg.backing);
            if (p == nullptr || p->gpu_owned == 0) {
                continue;
            }
            for (const SubRef other : p->subs) {
                const Sub* o = other == r ? nullptr : find_sub(other);
                if (o == nullptr || !o->gpu_owned || o->stalled) {
                    continue;
                }
                for (const Segment& oseg : o->segs) {
                    if (oseg.backing == seg.backing && oseg.in_page < seg.in_page + seg.size &&
                        seg.in_page < oseg.in_page + oseg.size) {
                        if (o->syncing) {
                            busy = true;
                            return false;
                        }
                        out.push_back(seg.backing);
                        found = true;
                        break;
                    }
                }
            }
        }
        return found;
    }

    // Stalled writes that completed meanwhile: their pages close again (the next access reads them back).
    void close_completed_stalls() {
        if (stalled_subs.empty()) {
            return;
        }
        ProtectBatch b;
        const std::vector<SubRef> stalled = stalled_subs;
        for (const SubRef r : stalled) {
            Sub* s = find_sub(r);
            if (s == nullptr) {
                std::erase(stalled_subs, r);
            } else if (!s->syncing && writes_complete(*s)) {
                unstall(r, *s, b);
            }
        }
        flush(b);
    }

    // --- CPU changes ------------------------------------------------------------------------------------

    void mark_cpu_write(Sub& s) {
        if (s.gpu_owned) {
            return;  // its pages are no-access: the CPU cannot have written it
        }
        if (s.uploading || s.syncing) {
            s.deferred_write = true;  // recorded once the upload has its version
            return;
        }
        if (!tracker.record_cpu_write(s.id, core::ByteSize{0}, core::ByteSize{s.size}).has_value()) {
            return;
        }
        ++s.cpu_serial;
        if (!s.cpu_dirty) {
            s.cpu_dirty = true;
            ++c.cpu_dirtied;
        }
    }

    bool page_readable(std::uintptr_t view) const {
        const auto v = views.find(view);
        if (v == views.end()) {
            return true;
        }
        const auto p = pages.find(v->second);
        return p == pages.end() || (!p->second.closed && !p->second.syncing);
    }

    // Pages of [address, address + size) (size 0: all watched) written since the last harvest -> every
    // subresource on their backing pages, whichever view it is registered through.
    void harvest(std::uintptr_t address, std::uint64_t size) {
        if (!changes) {
            return;
        }
        auto& written = scratch_written;
        written.clear();
        const std::uint64_t t0 = now_ns();
        changes->harvest(address, size, [this](std::uintptr_t page) { return page_readable(page); }, written);
        ++c.harvests;
        c.harvest_ns += now_ns() - t0;
        c.pages_written += written.size();
        for (const std::uintptr_t page : written) {
            const auto v = views.find(page);
            if (v == views.end()) {
                continue;
            }
            if (Page* p = find_page(v->second); p != nullptr) {
                for (const SubRef r : p->subs) {
                    if (Sub* s = find_sub(r); s != nullptr) {
                        mark_cpu_write(*s);
                    }
                }
            }
        }
    }

    void harvest_pages(std::vector<std::uintptr_t>& view_pages) {
        for_runs(view_pages, [&](std::uintptr_t start, std::uint64_t bytes) { harvest(start, bytes); });
    }

    // --- transfers --------------------------------------------------------------------------------------

    void poll_locked() {
        const std::uint64_t done = upload_queue != 0 ? transfers.completed_fence(upload_queue) : 0;
        for (std::size_t i = 0; i < pending_uploads.size();) {
            const PendingUpload u = pending_uploads[i];
            if (u.fence > done) {
                ++i;
                continue;
            }
            pending_uploads.erase(pending_uploads.begin() + static_cast<std::ptrdiff_t>(i));
            Sub* s = find_sub(u.ref);
            if (s == nullptr) {
                continue;
            }
            (void)tracker.complete_transfer(s->id, u.transfer, memory::VisibilityDomain::Graphics);
            if (s->upload_fence == u.fence) {
                s->upload_fence = 0;
                if (s->cpu_dirty && s->cpu_serial == u.serial) {
                    s->cpu_dirty = false;
                    ++c.cpu_synchronised;
                }
            }
        }
        close_completed_stalls();
        retirement.poll();
    }

    // --- lifetime ---------------------------------------------------------------------------------------

    void detach_segment(CoherencyTexture h, std::uint32_t i, const Segment& seg) {
        Page* p = find_page(seg.backing);
        if (p == nullptr) {
            return;
        }
        std::erase(p->subs, SubRef{h, i});
        if (--p->refs != 0) {
            return;
        }
        if (p->closed || p->writable) {
            ProtectBatch b;
            set_closed(*p, false, b);
            flush(b);
        }
        for (const std::uintptr_t v : p->views) {
            const auto it = views.find(v);
            if (it != views.end() && it->second == seg.backing) {
                views.erase(it);
                claims.erase(v);  // open now: nothing claimed is left (a claim being made is ended by its claimer)
                if (changes) {
                    changes->unwatch(v, kCoherencyPage);
                }
            }
        }
        release_host_view(seg.backing, *p);
        pages.erase(seg.backing);
    }

    void release_host_view(const BackingPage& bp, Page& p) {
        if (p.host_view != nullptr && resolver.release_host_view) {
            try {
                resolver.release_host_view(bp, p.host_view);
            } catch (...) {
            }
        }
        p.host_view = nullptr;
    }

    // Runs inside RetirementManager::poll on this thread, with the component lock held.
    void reclaim(CoherencyTexture h, std::uint32_t i) {
        Texture* t = find_texture(h);
        if (t == nullptr) {
            return;
        }
        Sub& s = t->subs[i];
        for (std::size_t k = 0; k < pending_uploads.size();) {
            if (pending_uploads[k].ref == SubRef{h, i}) {
                (void)tracker.complete_transfer(s.id, pending_uploads[k].transfer);
                pending_uploads.erase(pending_uploads.begin() + static_cast<std::ptrdiff_t>(k));
            } else {
                ++k;
            }
        }
        (void)tracker.unregister_resource(s.id);
        if (--t->unreclaimed != 0) {
            return;
        }
        for (std::uint32_t k = 0; k < t->subs.size(); ++k) {
            for (const Segment& seg : t->subs[k].segs) {
                detach_segment(h, k, seg);
            }
        }
        drops.push_back(std::move(t->host));
        textures.erase(h);
    }

    void drop_gpu_data(SubRef r, Sub& s, ProtectBatch& b) {
        unstall(r, s, b);
        (void)tracker.transition_ownership(s.id, ResourceOwnership::SharedExplicit, PageAccess::ReadWrite, true);
        s.gpu_owned = false;
        s.gpu_fences.clear();
        ++c.readbacks_avoided;
        for (const Segment& seg : s.segs) {
            if (Page* p = find_page(seg.backing); p != nullptr) {
                --p->gpu_owned;
                settle(*p, b);
            }
        }
    }

    // A released texture goes once nothing of it is GPU-owned (or its memory is gone) and no transfer runs:
    // through the retirement manager, after the fences of its uploads and GPU writes.
    void maybe_retire(CoherencyTexture h) {
        Texture* t = find_texture(h);
        if (t == nullptr || !t->released || t->retiring) {
            return;
        }
        for (const Sub& s : t->subs) {
            if (s.uploading || s.syncing || (s.gpu_owned && !t->memory_gone)) {
                return;
            }
        }
        ProtectBatch b;
        for (std::uint32_t i = 0; i < t->subs.size(); ++i) {
            if (t->subs[i].gpu_owned) {
                drop_gpu_data(SubRef{h, i}, t->subs[i], b);
            }
        }
        flush(b);
        t->retiring = true;
        const auto n = static_cast<std::uint32_t>(t->subs.size());
        t->unreclaimed = n;
        std::vector<memory::PhysicalAllocationId> ids;
        for (const Sub& s : t->subs) {
            ids.push_back(s.id);
        }
        for (std::uint32_t i = 0; i < n; ++i) {
            const auto r = tracker.retire_resource(ids[i], {}, [this, h, i]() { reclaim(h, i); });
            if (!r.has_value()) {
                reclaim(h, i);  // may erase the texture: `t` is not used after this loop
            }
        }
        retirement.poll();
    }

    // register_texture with the lock held: backing(page) answers a page's backing page, first_view(bp, views)
    // a backing page's views and host view (asked once per backing page this component does not know yet).
    template <typename Backing, typename FirstView>
    core::Result<CoherencyTexture> register_locked(const CoherencyTextureDesc& desc, std::shared_ptr<void> host,
                                                   Backing&& backing, FirstView&& first_view) {
        poll_locked();
        Texture t;
        t.address = desc.address;
        t.span = desc.span;
        t.gpu_writable = desc.gpu_writable;
        t.host = std::move(host);
        t.subs.resize(desc.subresources.size());
        for (std::size_t i = 0; i < desc.subresources.size(); ++i) {
            Sub& s = t.subs[i];
            s.offset = desc.subresources[i].offset;
            s.size = desc.subresources[i].size;
            s.id = memory::PhysicalAllocationId{++next_id};
            auto ok = tracker.register_resource(s.id, core::ByteSize{s.size}, PageAccess::ReadWrite, desc.gpu_writable);
            if (ok.has_value() && desc.gpu_writable) {
                ok = tracker.transition_ownership(s.id, ResourceOwnership::SharedExplicit, PageAccess::ReadWrite, true);
            }
            if (ok.has_value()) {
                // What the memory holds is the texture's contents until uploaded.
                ok = tracker.record_cpu_write(s.id, core::ByteSize{0}, core::ByteSize{s.size});
            }
            if (!ok.has_value()) {
                for (std::size_t k = 0; k <= i; ++k) {
                    (void)tracker.unregister_resource(t.subs[k].id);
                }
                drops.push_back(std::move(t.host));
                return std::unexpected(ok.error());
            }
            s.cpu_serial = 1;
            const std::uintptr_t end = desc.address + s.offset + s.size;
            for (std::uintptr_t a = desc.address + s.offset; a < end;) {
                const std::uintptr_t page = a & ~kPageMask;
                const std::uintptr_t stop = std::min<std::uintptr_t>(end, page + kCoherencyPage);
                s.segs.push_back(Segment{a, static_cast<std::uint32_t>(stop - a), static_cast<std::uint32_t>(a - page),
                                         backing(page)});
                a = stop;
            }
        }
        const CoherencyTexture h = ++next_texture;
        Texture& tex = textures.emplace(h, std::move(t)).first->second;
        std::vector<std::uintptr_t> rejoined_closed;
        for (std::uint32_t i = 0; i < tex.subs.size(); ++i) {
            for (const Segment& seg : tex.subs[i].segs) {
                Page& p = pages[seg.backing];
                if (p.refs == 0) {
                    p.host_view = first_view(seg.backing, p.views);
                    const std::uintptr_t own = seg.va & ~kPageMask;
                    if (std::find(p.views.begin(), p.views.end(), own) == p.views.end()) {
                        p.views.push_back(own);
                    }
                    for (const std::uintptr_t v : p.views) {
                        views.insert_or_assign(v, seg.backing);
                        if (changes) {
                            changes->watch(v, kCoherencyPage);
                        }
                        widen(v);
                    }
                } else if (const std::uintptr_t own = seg.va & ~kPageMask;
                           std::find(p.views.begin(), p.views.end(), own) == p.views.end()) {
                    // The page outlived its views (memory_released while a texture on it lives on): this texture's
                    // view joins it again, closed with it if it is (as without claims: no claim is made under the
                    // lock), so that a GPU write through the new texture closes it.
                    p.views.push_back(own);
                    views.insert_or_assign(own, seg.backing);
                    if (changes) {
                        changes->watch(own, kCoherencyPage);
                    }
                    widen(own);
                    if (p.closed) {
                        rejoined_closed.push_back(own);
                    }
                }
                ++p.refs;
                if (std::find(p.subs.begin(), p.subs.end(), SubRef{h, i}) == p.subs.end()) {
                    p.subs.push_back(SubRef{h, i});
                }
                if (p.gpu_owned > 0) {
                    // Made over GPU-owned data a released texture left: its contents are the new texture's.
                    for (const SubRef r : p.subs) {
                        const Texture* owner_tex = find_texture(r.texture);
                        if (owner_tex != nullptr && owner_tex->released && owner_tex->subs[r.sub].gpu_owned) {
                            orphan_pages.push_back(seg.backing);
                            break;
                        }
                    }
                }
            }
        }
        close_pages(rejoined_closed);
        return h;
    }

    // --- claims (BackingResolver::claim) -----------------------------------------------------------------

    // Marks the open views of `p` that have the title's protection (no claim state, nothing remembered) as
    // Claiming and appends them (lock held).
    void claimable_views(const Page& p, std::vector<ClaimTicket>& out) {
        for (const std::uintptr_t v : p.views) {
            if (!claims.contains(v) && !saved_protection.contains(v)) {
                const std::uint64_t serial = ++next_claim;
                claims.emplace(v, ClaimState{ViewClaim::Claiming, false, serial});
                out.push_back(ClaimTicket{v, serial, false});
            }
        }
    }

    // Claims the views, in runs of contiguous pages. Called WITHOUT the lock (the claim takes the runtime's
    // memory lock): touches only `tickets`; the counts are added by finish_claims.
    struct ClaimCost {
        std::uint64_t calls{0};
        std::uint64_t ns{0};
    };
    ClaimCost make_claims(std::vector<ClaimTicket>& tickets) const {
        ClaimCost cost;
        std::sort(tickets.begin(), tickets.end(),
                  [](const ClaimTicket& a, const ClaimTicket& b) { return a.view < b.view; });
        std::size_t i = 0;
        while (i < tickets.size()) {
            std::size_t j = i + 1;
            while (j < tickets.size() && tickets[j].view == tickets[j - 1].view + kCoherencyPage) {
                ++j;
            }
            const std::uint64_t t0 = now_ns();
            bool ok = false;
            try {
                ok = resolver.claim(tickets[i].view, static_cast<std::uint64_t>(j - i) * kCoherencyPage);
            } catch (...) {
                ok = false;
            }
            cost.ns += now_ns() - t0;
            ++cost.calls;
            for (std::size_t k = i; k < j; ++k) {
                tickets[k].ok = ok;
            }
            i = j;
        }
        return cost;
    }

    // Lock held again: each view's claim becomes Claimed (or Refused: the runtime claimed nothing). A view that
    // left meanwhile (released, its texture gone) has its claim ended. A disturbed view's claim is ended (it may
    // hold the host's protection as the title's) and the view gets what its page needs, as without claims.
    void finish_claims(const std::vector<ClaimTicket>& tickets, const ClaimCost& cost) {
        c.claims += cost.calls;
        c.claim_ns += cost.ns;
        std::vector<std::uintptr_t> gone;
        std::vector<std::uintptr_t> redo;
        for (const ClaimTicket& t : tickets) {
            const auto it = claims.find(t.view);
            if (it == claims.end() || it->second.serial != t.serial) {
                if (t.ok && it == claims.end()) {
                    gone.push_back(t.view);
                }
                continue;
            }
            if (!t.ok) {
                ++c.claims_refused;
                it->second.state = ViewClaim::Refused;
                it->second.disturbed = false;
            } else if (it->second.disturbed) {
                claims.erase(it);
                redo.push_back(t.view);
            } else {
                it->second.state = ViewClaim::Claimed;
            }
        }
        for_runs(gone, [&](std::uintptr_t start, std::uint64_t bytes) { (void)unclaim_raw(start, bytes); });
        if (redo.empty()) {
            return;
        }
        const std::uint64_t t0 = now_ns();
        for_runs(redo, [&](std::uintptr_t start, std::uint64_t bytes) { (void)unclaim_raw(start, bytes); });
        // What each needs now (0: nothing remembered, it has the title's protection), in runs of equal ones.
        std::vector<std::pair<std::uintptr_t, DWORD>> want;
        for (const std::uintptr_t v : redo) {
            const Page* p = page_of_view(v);
            const auto saved = saved_protection.find(v);
            if (p != nullptr && p->closed) {
                want.emplace_back(v, PAGE_NOACCESS);
            } else if (p != nullptr && p->writable) {
                want.emplace_back(v, PAGE_READWRITE);
            } else if (saved != saved_protection.end()) {
                want.emplace_back(v, saved->second);
                saved_protection.erase(saved);
            }
        }
        std::size_t i = 0;
        while (i < want.size()) {
            std::size_t j = i + 1;
            while (j < want.size() && want[j].first == want[j - 1].first + kCoherencyPage &&
                   want[j].second == want[i].second) {
                ++j;
            }
            protect(want[i].first, static_cast<std::uint64_t>(j - i) * kCoherencyPage, want[i].second);
            i = j;
        }
        c.protect_ns += now_ns() - t0;
    }

    // After the protection changes the claims were made for: a Claimed view of a closed page is no-access
    // (unless close_pages just made it so); one of a page that is open is unclaimed again.
    void apply_claims(const std::vector<ClaimTicket>& tickets) {
        std::vector<std::uintptr_t> close;
        std::vector<std::uintptr_t> open;
        for (const ClaimTicket& t : tickets) {
            const auto it = claims.find(t.view);
            if (it == claims.end() || it->second.serial != t.serial || it->second.state != ViewClaim::Claimed) {
                continue;
            }
            const Page* p = page_of_view(t.view);
            if (p != nullptr && p->closed) {
                if (!just_closed.contains(t.view)) {
                    close.push_back(t.view);
                }
            } else {
                claims.erase(it);
                open.push_back(t.view);
            }
        }
        just_closed.clear();
        collect_closed = false;
        for_runs(close, [&](std::uintptr_t start, std::uint64_t bytes) {
            const std::uint64_t t0 = now_ns();
            protect(start, bytes, PAGE_NOACCESS);
            c.protect_ns += now_ns() - t0;
        });
        for_runs(open, [&](std::uintptr_t start, std::uint64_t bytes) { unclaim_run(start, bytes); });
    }

    // --- synchronisation (GPU -> CPU) -------------------------------------------------------------------

    struct Job {
        SubRef ref;
        void* host{nullptr};
        std::uint64_t offset{0};
        std::uint64_t size{0};
        std::uintptr_t va{0};
        std::vector<FenceDependency> fences;
        std::uint64_t serial{0};
        bool direct{false};
        bool drop{false};
        bool ok{false};
        bool stalled{false};  // a write's queue waits for a CPU signal: nothing read back
        std::vector<std::pair<std::uint8_t*, std::uint32_t>> pieces;  // writable pointer per segment
        std::uint64_t wait_ns{0};
        std::uint64_t waits{0};
        std::uint64_t readback_ns{0};
    };

    void run_job(Job& j) {
        try {
            const std::uint64_t t0 = now_ns();
            for (const FenceDependency& f : j.fences) {
                // Only the fences of this subresource's own writes, one per queue: no global wait.
                if (transfers.completed_fence(f.domain.value()) < f.required_epoch) {
                    ++j.waits;
                    const FenceWait w = transfers.wait_fence(f.domain.value(), f.required_epoch);
                    if (w != FenceWait::Reached) {
                        j.stalled = w == FenceWait::Stalled;
                        j.wait_ns = now_ns() - t0;
                        return;
                    }
                }
            }
            const std::uint64_t t1 = now_ns();
            j.wait_ns = t1 - t0;
            if (j.direct) {
                j.ok = transfers.readback(j.host, j.ref.sub, j.offset,
                                          std::span<std::uint8_t>{reinterpret_cast<std::uint8_t*>(j.va),
                                                                  static_cast<std::size_t>(j.size)});
            } else {
                auto* staging = static_cast<std::uint8_t*>(
                    VirtualAlloc(nullptr, static_cast<SIZE_T>(j.size), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
                if (staging != nullptr) {
                    std::uint64_t at = 0;
                    for (const auto& [ptr, n] : j.pieces) {
                        std::memcpy(staging + at, ptr, n);
                        at += n;
                    }
                    j.ok = transfers.readback(j.host, j.ref.sub, j.offset,
                                              std::span<std::uint8_t>{staging, static_cast<std::size_t>(j.size)});
                    if (j.ok) {
                        at = 0;
                        for (const auto& [ptr, n] : j.pieces) {
                            std::memcpy(ptr, staging + at, n);
                            at += n;
                        }
                    }
                    VirtualFree(staging, 0, MEM_RELEASE);
                }
            }
            j.readback_ns = now_ns() - t1;
        } catch (...) {
            j.ok = false;
        }
    }

    // Synchronises every GPU-owned subresource on the `start` backing pages and, transitively, those sharing a
    // page with them (so that every page it touches ends accessible). Called and returns with the lock held;
    // releases it while waiting and reading back. False if a readback failed (the data stays GPU-owned).
    bool synchronise(Lock& lk, std::vector<BackingPage> start) {
        const DWORD self = GetCurrentThreadId();
        for (;;) {
            std::unordered_set<BackingPage, BackingHash> in_closure;
            std::vector<BackingPage> closure;
            std::vector<SubRef> subs;
            const std::uint64_t stamp = ++visit_stamp;
            bool busy = false;
            std::vector<BackingPage> work = start;
            while (!work.empty() && !busy) {
                const BackingPage bp = work.back();
                work.pop_back();
                if (in_closure.contains(bp)) {
                    continue;
                }
                Page* p = find_page(bp);
                if (p == nullptr) {
                    continue;
                }
                if (p->syncing) {
                    if (p->sync_owner == self) {
                        return false;
                    }
                    busy = true;
                    break;
                }
                if (p->gpu_owned == 0) {
                    continue;
                }
                in_closure.insert(bp);
                closure.push_back(bp);
                for (const SubRef r : p->subs) {
                    Sub* s = find_sub(r);
                    if (s == nullptr || !s->gpu_owned || s->visit == stamp) {
                        continue;
                    }
                    if (s->uploading) {
                        busy = true;
                        break;
                    }
                    if (s->stalled) {
                        if (!writes_complete(*s)) {
                            continue;  // still behind its CPU-signalled wait: the memory stays as it is
                        }
                        ProtectBatch done;
                        unstall(r, *s, done);
                        flush(done);
                    }
                    s->visit = stamp;
                    subs.push_back(r);
                    for (const Segment& seg : s->segs) {
                        work.push_back(seg.backing);
                    }
                }
            }
            if (busy) {
                lk.wait();
                continue;
            }
            if (subs.empty()) {
                return true;
            }

            // Write path: through host views (the title's views stay no-access until the data is complete),
            // else make the title's views writable first (their own protection comes back when it ends).
            bool host_path = true;
            for (const BackingPage& bp : closure) {
                host_path = host_path && pages[bp].host_view != nullptr;
            }
            ProtectBatch b;
            for (const BackingPage& bp : closure) {
                Page& p = pages[bp];
                p.syncing = true;
                p.sync_owner = self;
                if (!host_path && p.closed) {
                    if (restores_writable(p)) {
                        set_closed(p, false, b);  // its own protection lets the readback write: one change
                    } else {
                        set_writable(p, b);
                    }
                }
            }
            flush(b);
            std::vector<Job> jobs;
            jobs.reserve(subs.size());
            for (const SubRef r : subs) {
                Texture& t = *find_texture(r.texture);
                Sub& s = t.subs[r.sub];
                s.syncing = true;
                Job j;
                j.ref = r;
                j.host = t.host.get();
                j.offset = s.offset;
                j.size = s.size;
                j.va = t.address + s.offset;
                j.fences = s.gpu_fences;
                j.serial = s.write_serial;
                j.direct = !host_path && !t.memory_gone;
                if (!j.direct) {
                    for (const Segment& seg : s.segs) {
                        Page& p = pages[seg.backing];
                        std::uint8_t* base = p.host_view != nullptr ? p.host_view
                                             : p.views.empty()      ? nullptr
                                                                    : reinterpret_cast<std::uint8_t*>(p.views.front());
                        if (base == nullptr) {
                            j.drop = true;
                            break;
                        }
                        j.pieces.emplace_back(base + seg.in_page, seg.size);
                    }
                }
                jobs.push_back(std::move(j));
            }

            ++t_sync_depth;
            lk.release();
            for (Job& j : jobs) {
                if (!j.drop) {
                    run_job(j);
                }
            }
            lk.acquire();
            --t_sync_depth;

            bool all_ok = true;
            std::vector<SubRef> synced;
            std::vector<CoherencyTexture> touched;
            ProtectBatch b2;
            for (Job& j : jobs) {
                Sub& s = *find_sub(j.ref);
                s.syncing = false;
                c.fence_wait_ns += j.wait_ns;
                c.fence_waits += j.waits;
                c.readback_ns += j.readback_ns;
                touched.push_back(j.ref.texture);
                if (s.write_serial != j.serial) {
                    continue;  // written again meanwhile: still the GPU's
                }
                if (j.drop) {
                    drop_gpu_data(j.ref, s, b2);
                    continue;
                }
                if (j.stalled) {
                    // The write cannot run before a CPU signal: the CPU gets the memory as it is; the pages close
                    // again once the write completed (close_completed_stalls).
                    stall(j.ref, s);
                    ++c.stalled_waits;
                    continue;
                }
                if (!j.ok) {
                    all_ok = false;
                    continue;
                }
                FenceDependency latest{};
                for (const FenceDependency& f : j.fences) {
                    if (f.required_epoch >= latest.required_epoch) {
                        latest = f;
                    }
                }
                if (const auto tid = tracker.schedule_gpu_to_cpu_readback(s.id, core::ByteSize{0},
                                                                          core::ByteSize{s.size}, latest);
                    tid.has_value()) {
                    (void)tracker.complete_transfer(s.id, *tid, memory::VisibilityDomain::Cpu);
                }
                (void)tracker.transition_ownership(s.id, ResourceOwnership::SharedExplicit, PageAccess::ReadWrite,
                                                   true);
                s.gpu_owned = false;
                s.gpu_fences.clear();
                ++c.to_cpu_owned;
                ++c.readbacks;
                c.bytes_read_back += s.size;
                for (const Segment& seg : s.segs) {
                    --pages[seg.backing].gpu_owned;
                }
                synced.push_back(j.ref);
            }
            // Our own writes are not the title's: rebaseline the change source over every view of the pages
            // (before a host-path page opens, so no title write can fall in between). Another subresource whose
            // bytes the readback overwrote (an alias) changed for the CPU: it becomes CPU-dirty.
            std::vector<std::uintptr_t> rewritten;
            for (const SubRef r : synced) {
                const Sub& s = *find_sub(r);
                for (const Segment& seg : s.segs) {
                    const Page& p = pages[seg.backing];
                    rewritten.insert(rewritten.end(), p.views.begin(), p.views.end());
                }
            }
            if (changes) {
                const CpuChangeSource::PageContents contents = [this](std::uintptr_t view) -> const std::uint8_t* {
                    const auto v = views.find(view);
                    const Page* p = v == views.end() ? nullptr : find_page(v->second);
                    return p != nullptr && p->host_view != nullptr ? p->host_view
                                                                   : reinterpret_cast<const std::uint8_t*>(view);
                };
                for_runs(rewritten, [&](std::uintptr_t a, std::uint64_t n) { changes->rebaseline(a, n, contents); });
            }
            for (const SubRef r : synced) {
                const Sub& s = *find_sub(r);
                for (const Segment& seg : s.segs) {
                    for (const SubRef other : pages[seg.backing].subs) {
                        if (std::find(synced.begin(), synced.end(), other) != synced.end()) {
                            continue;
                        }
                        Sub* o = find_sub(other);
                        if (o == nullptr || o->gpu_owned) {
                            continue;
                        }
                        for (const Segment& oseg : o->segs) {
                            if (oseg.backing == seg.backing && oseg.in_page < seg.in_page + seg.size &&
                                seg.in_page < oseg.in_page + oseg.size) {
                                mark_cpu_write(*o);
                                break;
                            }
                        }
                    }
                }
            }
            for (Job& j : jobs) {
                Sub& s = *find_sub(j.ref);
                if (s.deferred_write) {
                    s.deferred_write = false;
                    mark_cpu_write(s);
                }
            }
            for (const BackingPage& bp : closure) {
                Page& p = pages[bp];
                p.syncing = false;
                p.sync_owner = 0;
                settle(p, b2);
            }
            flush(b2);
            WakeAllConditionVariable(&cv);
            for (const CoherencyTexture h : touched) {
                maybe_retire(h);
            }
            return all_ok;
        }
    }

    bool fault(std::uintptr_t address) noexcept {
        try {
            const std::uintptr_t page = address & ~kPageMask;
            if (page < lo.load(std::memory_order_acquire) || page >= hi.load(std::memory_order_acquire)) {
                return false;
            }
            const DWORD self = GetCurrentThreadId();
            if (owner.load(std::memory_order_relaxed) == self || t_sync_depth > 0) {
                return false;  // a fault under our own lock or inside our own synchronisation: never wait on self
            }
            Lock lk(*this);
            bool started = false;
            bool waited = false;
            // Gone from the maps after a synchronisation (a released texture retired by it): resume if open.
            const auto resumable = [page] {
                MEMORY_BASIC_INFORMATION mbi{};
                return VirtualQuery(reinterpret_cast<void*>(page), &mbi, sizeof mbi) != 0 && mbi.State == MEM_COMMIT &&
                       (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) == 0;
            };
            for (;;) {
                const auto v = views.find(page);
                Page* p = v == views.end() ? nullptr : find_page(v->second);
                if (p == nullptr) {
                    const bool resume = (started || waited) && resumable();
                    if (resume && !started) {
                        ++c.fault_waits;
                    }
                    return resume;
                }
                if (p->syncing) {
                    if (p->sync_owner == self) {
                        return false;
                    }
                    lk.wait();
                    waited = true;
                    continue;
                }
                if (p->closed) {
                    if (!started) {
                        ++c.faults;
                    }
                    started = true;
                    if (!synchronise(lk, {v->second})) {
                        return false;
                    }
                    continue;
                }
                if (!started && !waited && !resumable()) {
                    return false;  // open to us, yet it faulted: not this component's
                }
                if (!started) {
                    ++c.fault_waits;
                }
                return true;
            }
        } catch (...) {
            return false;
        }
    }
};

// ---------------------------------------------------------------------------------------------------------
// The process-wide vectored handler
// ---------------------------------------------------------------------------------------------------------

namespace {

SRWLOCK g_registry = SRWLOCK_INIT;
std::vector<ConsoleCoherency::Impl*>* g_instances = nullptr;
PVOID g_handler = nullptr;

LONG CALLBACK coherency_fault_handler(EXCEPTION_POINTERS* ep) noexcept {
    if (ep == nullptr || ep->ExceptionRecord == nullptr) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const EXCEPTION_RECORD* rec = ep->ExceptionRecord;
    if (rec->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || rec->NumberParameters < 2) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const auto address = static_cast<std::uintptr_t>(rec->ExceptionInformation[1]);
    // Find and pin the instances whose pages could hold the address; no allocation, no lock kept.
    ConsoleCoherency::Impl* hits[8]{};
    std::size_t n = 0;
    AcquireSRWLockShared(&g_registry);
    if (g_instances != nullptr) {
        for (ConsoleCoherency::Impl* im : *g_instances) {
            if (n < std::size(hits) && address >= im->lo.load(std::memory_order_acquire) &&
                address < im->hi.load(std::memory_order_acquire)) {
                im->in_flight.fetch_add(1, std::memory_order_acq_rel);
                hits[n++] = im;
            }
        }
    }
    ReleaseSRWLockShared(&g_registry);
    bool handled = false;
    for (std::size_t i = 0; i < n; ++i) {
        if (!handled) {
            handled = hits[i]->fault(address);
        }
        hits[i]->in_flight.fetch_sub(1, std::memory_order_acq_rel);
    }
    return handled ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}

bool register_instance(ConsoleCoherency::Impl* im) {
    AcquireSRWLockExclusive(&g_registry);
    bool ok = true;
    try {
        if (g_instances == nullptr) {
            g_instances = new std::vector<ConsoleCoherency::Impl*>();
        }
        if (g_handler == nullptr) {
            g_handler = AddVectoredExceptionHandler(1u, &coherency_fault_handler);
        }
        ok = g_handler != nullptr;
        if (ok) {
            g_instances->push_back(im);
        }
    } catch (...) {
        ok = false;
    }
    ReleaseSRWLockExclusive(&g_registry);
    return ok;
}

void unregister_instance(ConsoleCoherency::Impl* im) {
    AcquireSRWLockExclusive(&g_registry);
    if (g_instances != nullptr) {
        std::erase(*g_instances, im);
        if (g_instances->empty() && g_handler != nullptr) {
            (void)RemoveVectoredExceptionHandler(g_handler);
            g_handler = nullptr;
        }
    }
    ReleaseSRWLockExclusive(&g_registry);
    while (im->in_flight.load(std::memory_order_acquire) != 0) {
        Sleep(0);
    }
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------
// Public interface
// ---------------------------------------------------------------------------------------------------------

ConsoleCoherency::ConsoleCoherency(CoherencyTransfers transfers, std::unique_ptr<CpuChangeSource> changes,
                                   BackingResolver resolver, bool install_fault_handler)
    : impl_(std::make_unique<Impl>(std::move(transfers), std::move(changes), std::move(resolver))) {
    if (install_fault_handler) {
        impl_->registered = register_instance(impl_.get());
    }
}

ConsoleCoherency::~ConsoleCoherency() {
    if (impl_->registered) {
        unregister_instance(impl_.get());
    }
    Impl::Lock lk(*impl_);
    ProtectBatch b;
    for (auto& [bp, p] : impl_->pages) {
        if (p.closed || p.writable) {
            impl_->set_closed(p, false, b);
        }
    }
    impl_->flush(b);
    for (auto& [bp, p] : impl_->pages) {
        impl_->release_host_view(bp, p);
    }
}

CoherencyQueue ConsoleCoherency::register_queue(memory::CompletionDomainType /*type*/) {
    return impl_->queues.fetch_add(1, std::memory_order_acq_rel) + 1u;
}

void ConsoleCoherency::set_upload_queue(CoherencyQueue queue) noexcept {
    Impl::Lock lk(*impl_);
    impl_->upload_queue = queue;
}

core::Result<CoherencyTexture> ConsoleCoherency::register_texture(const CoherencyTextureDesc& desc,
                                                                  std::shared_ptr<void> host) {
    if (desc.address == 0 || desc.span == 0 || desc.subresources.empty()) {
        return std::unexpected(error(core::ErrorCategory::InvalidArgument, "empty title texture"));
    }
    for (const CoherencySubresource& s : desc.subresources) {
        if (s.size == 0 || s.offset > desc.span || s.size > desc.span - s.offset) {
            return std::unexpected(error(core::ErrorCategory::OutOfBounds, "subresource outside the texture"));
        }
    }
    Impl& im = *impl_;
    // The backing, views and host views of the texture's pages are resolved with no lock held (the resolver may
    // take the runtime's memory lock); a map or release of memory meanwhile (layout_epoch) resolves again.
    struct ResolvedPage {
        std::vector<std::uintptr_t> views;
        std::uint8_t* host{nullptr};
        bool used{false};
    };
    struct Resolution {
        std::unordered_map<std::uintptr_t, BackingPage> backing;
        std::unordered_map<BackingPage, ResolvedPage, BackingHash> pages;
    };
    const auto release_unused = [&im](Resolution& r) noexcept {
        for (auto& [bp, rp] : r.pages) {
            if (rp.host != nullptr && !rp.used && im.resolver.release_host_view) {
                try {
                    im.resolver.release_host_view(bp, rp.host);
                } catch (...) {
                }
            }
            rp.host = nullptr;
        }
    };
    const auto resolve = [&](Resolution& r) {
        for (const CoherencySubresource& sr : desc.subresources) {
            const std::uintptr_t end = desc.address + sr.offset + sr.size;
            for (std::uintptr_t page = (desc.address + sr.offset) & ~kPageMask; page < end; page += kCoherencyPage) {
                if (r.backing.contains(page)) {
                    continue;
                }
                BackingPage bp{0, page};
                if (!im.resolver.backing_of || !im.resolver.backing_of(page, bp)) {
                    bp = BackingPage{0, page};
                }
                r.backing.emplace(page, bp);
                if (!r.pages.contains(bp)) {
                    ResolvedPage& rp = r.pages[bp];
                    if (im.resolver.views_of) {
                        im.resolver.views_of(bp, rp.views);
                    }
                    rp.host = im.resolver.host_view ? im.resolver.host_view(bp) : nullptr;
                }
            }
        }
    };
    for (;;) {
        const std::uint64_t epoch = im.layout_epoch.load(std::memory_order_acquire);
        Resolution r;
        try {
            resolve(r);
        } catch (...) {
            release_unused(r);
            throw;
        }
        Impl::Lock lk(im);
        if (im.layout_epoch.load(std::memory_order_acquire) != epoch) {
            lk.release();
            release_unused(r);
            continue;
        }
        auto result = im.register_locked(desc, std::move(host), [&r](std::uintptr_t page) { return r.backing.at(page); },
                                         [&r](const BackingPage& bp, std::vector<std::uintptr_t>& views) {
                                             ResolvedPage& rp = r.pages.at(bp);
                                             views = std::move(rp.views);
                                             rp.used = true;
                                             return rp.host;
                                         });
        lk.release();
        release_unused(r);
        return result;
    }
}

void ConsoleCoherency::release_texture(CoherencyTexture texture) {
    Impl& im = *impl_;
    Impl::Lock lk(im);
    Texture* t = im.find_texture(texture);
    if (t == nullptr || t->released) {
        return;
    }
    t->released = true;
    im.maybe_retire(texture);
}

void ConsoleCoherency::note_cpu_write(CoherencyTexture texture, std::uint32_t subresource) {
    Impl& im = *impl_;
    Impl::Lock lk(im);
    Texture* t = im.find_texture(texture);
    if (t == nullptr) {
        return;
    }
    for (std::uint32_t i = 0; i < t->subs.size(); ++i) {
        if (subresource == kAllSubresources || subresource == i) {
            im.mark_cpu_write(t->subs[i]);
        }
    }
}

core::Result<UploadWait> ConsoleCoherency::before_submission(CoherencyQueue /*queue*/, const SubmissionAccess& access) {
    Impl& im = *impl_;
    Impl::Lock lk(im);
    im.poll_locked();
    if (!im.orphan_pages.empty()) {
        std::vector<BackingPage> orphans;
        orphans.swap(im.orphan_pages);
        if (!im.synchronise(lk, std::move(orphans))) {
            return std::unexpected(error(core::ErrorCategory::InvalidState, "synchronising released GPU data failed"));
        }
    }
    std::vector<SubRef> considered;
    std::vector<SubRef> uploads;
    std::vector<BackingPage> closed;
    std::vector<BackingPage> aliased;
    std::uint64_t wait = 0;
    std::uint64_t avoided = 0;
    for (;;) {
        im.harvest(0, 0);
        considered.clear();
        uploads.clear();
        closed.clear();
        wait = 0;
        avoided = 0;
        const std::uint64_t stamp = ++im.visit_stamp;
        const auto consider = [&](CoherencyTexture h, std::uint32_t sub) {
            Texture* t = im.find_texture(h);
            if (t == nullptr || t->memory_gone) {
                return;
            }
            for (std::uint32_t i = 0; i < t->subs.size(); ++i) {
                if ((sub == kAllSubresources || sub == i) && t->subs[i].visit != stamp) {
                    t->subs[i].visit = stamp;
                    considered.push_back(SubRef{h, i});
                }
            }
        };
        if (access.reads_all_textures) {
            for (auto& [h, t] : im.textures) {
                if (!t.released) {
                    consider(h, kAllSubresources);
                }
            }
        }
        for (const SubresourceAccess& a : access.reads) {
            consider(a.texture, a.subresource);
        }
        for (const SubresourceAccess& a : access.writes) {
            if (!a.overwrites) {
                consider(a.texture, a.subresource);
            }
        }
        bool busy = false;
        aliased.clear();
        for (const SubRef r : considered) {
            Sub& s = *im.find_sub(r);
            if (s.syncing || s.uploading) {
                busy = true;
                break;
            }
            if (s.gpu_owned) {
                continue;  // the host texture is authoritative: never uploaded over
            }
            // Another texture's GPU-owned data over these bytes is what the console's memory holds now: it is
            // read back first, which makes this subresource CPU-changed (synchronise marks it), then uploaded.
            if (im.aliased_gpu_data(r, s, aliased, busy)) {
                continue;
            }
            if (busy) {
                break;
            }
            const bool pending = s.upload_fence != 0;
            if (s.cpu_dirty && !(pending && s.upload_serial == s.cpu_serial)) {
                bool open = true;
                for (const Segment& seg : s.segs) {
                    const Page& p = im.pages[seg.backing];
                    if (p.closed || p.syncing) {
                        closed.push_back(seg.backing);  // the upload reads it: GPU-owned data there comes first
                        open = false;
                    }
                }
                if (open) {
                    uploads.push_back(r);
                }
            } else if (pending) {
                wait = std::max(wait, s.upload_fence);
            } else {
                ++avoided;
            }
        }
        if (busy) {
            lk.wait();
            continue;
        }
        if (!closed.empty() || !aliased.empty()) {
            if (!aliased.empty()) {
                ++im.c.alias_synchronisations;
                closed.insert(closed.end(), aliased.begin(), aliased.end());
            }
            if (!im.synchronise(lk, std::move(closed))) {
                return std::unexpected(error(core::ErrorCategory::InvalidState, "synchronising GPU data failed"));
            }
            closed = {};
            continue;
        }
        break;
    }
    im.c.uploads_avoided += avoided;
    if (uploads.empty()) {
        return UploadWait{wait != 0 ? im.upload_queue : 0, wait};
    }
    std::vector<UploadRequest> requests;
    std::vector<std::uint64_t> serials;
    for (const SubRef r : uploads) {
        Texture& t = *im.find_texture(r.texture);
        Sub& s = t.subs[r.sub];
        s.uploading = true;
        serials.push_back(s.cpu_serial);
        requests.push_back(UploadRequest{t.host.get(), r.sub, s.offset,
                                         std::span<const std::uint8_t>{reinterpret_cast<const std::uint8_t*>(t.address),
                                                                       static_cast<std::size_t>(t.span)}});
    }
    lk.release();
    const std::uint64_t t0 = now_ns();
    std::uint64_t fence = 0;
    try {
        fence = im.transfers.upload(requests);
    } catch (...) {
        fence = 0;
    }
    const std::uint64_t dt = now_ns() - t0;
    lk.acquire();
    im.c.upload_ns += dt;
    for (std::size_t k = 0; k < uploads.size(); ++k) {
        Sub& s = *im.find_sub(uploads[k]);
        s.uploading = false;
        if (fence != 0) {
            const auto tid = im.tracker.schedule_cpu_to_gpu_upload(
                s.id, core::ByteSize{0}, core::ByteSize{s.size},
                FenceDependency{memory::CompletionDomainId{im.upload_queue}, fence});
            if (tid.has_value()) {
                im.pending_uploads.push_back(PendingUpload{uploads[k], *tid, fence, serials[k]});
            }
            s.upload_fence = fence;
            s.upload_serial = serials[k];
            ++im.c.uploads;
            im.c.bytes_uploaded += s.size;
        }
        if (s.deferred_write) {
            s.deferred_write = false;
            im.mark_cpu_write(s);
        }
    }
    WakeAllConditionVariable(&im.cv);
    for (const SubRef r : uploads) {
        im.maybe_retire(r.texture);
    }
    if (fence == 0) {
        return std::unexpected(error(core::ErrorCategory::InvalidState, "the upload of a title texture failed"));
    }
    return UploadWait{im.upload_queue, std::max(wait, fence)};
}

void ConsoleCoherency::after_submission(CoherencyQueue queue, std::uint64_t fence,
                                        std::span<const SubresourceAccess> writes,
                                        std::span<const SubresourceAccess> state_changes) {
    Impl& im = *impl_;
    Impl::Lock lk(im);
    im.poll_locked();
    // With claims, the open views of the pages that close here are claimed first - outside the lock, which the
    // claim must not be made under (LOCK ORDER) - so that the title keeps seeing its own protection.
    std::vector<Impl::ClaimTicket> tickets;
    im.collect_closed = false;
    im.just_closed.clear();
    if (im.with_claims()) {
        for (const SubresourceAccess& w : writes) {
            const Texture* t = im.find_texture(w.texture);
            if (t == nullptr || t->memory_gone) {
                continue;
            }
            for (std::uint32_t i = 0; i < t->subs.size(); ++i) {
                const Sub& s = t->subs[i];
                if ((w.subresource != kAllSubresources && w.subresource != i) || s.gpu_owned) {
                    continue;
                }
                for (const Segment& seg : s.segs) {
                    const Page* p = im.find_page(seg.backing);
                    if (p != nullptr && !p->closed && !p->writable && !p->syncing) {
                        im.claimable_views(*p, tickets);
                    }
                }
            }
        }
        if (!tickets.empty()) {
            lk.release();
            const Impl::ClaimCost cost = im.make_claims(tickets);
            lk.acquire();
            im.finish_claims(tickets, cost);
            im.collect_closed = true;
        }
    }
    ProtectBatch b;
    const FenceDependency dep{memory::CompletionDomainId{queue}, fence};
    for (const SubresourceAccess& w : writes) {
        Texture* t = im.find_texture(w.texture);
        if (t == nullptr || t->memory_gone) {
            continue;
        }
        for (std::uint32_t i = 0; i < t->subs.size(); ++i) {
            if (w.subresource != kAllSubresources && w.subresource != i) {
                continue;
            }
            Sub& s = t->subs[i];
            if (!s.gpu_owned) {
                // The title's writes to these pages since the last harvest belong to the other data on them:
                // take them before the pages close.
                std::vector<std::uintptr_t> view_pages;
                for (const Segment& seg : s.segs) {
                    const Page& p = im.pages[seg.backing];
                    view_pages.insert(view_pages.end(), p.views.begin(), p.views.end());
                }
                im.harvest_pages(view_pages);
                (void)im.tracker.transition_ownership(s.id, ResourceOwnership::GpuExclusive, PageAccess::NoAccess, true);
                s.gpu_owned = true;
                ++im.c.to_gpu_owned;
                for (const Segment& seg : s.segs) {
                    Page& p = im.pages[seg.backing];
                    ++p.gpu_owned;
                    im.settle(p, b);
                }
            } else {
                ++im.c.readbacks_avoided;  // the earlier GPU write is superseded without having been read back
            }
            (void)im.tracker.record_gpu_write(s.id, core::ByteSize{0}, core::ByteSize{s.size},
                                              memory::VisibilityDomain::Graphics, dep);
            bool found = false;
            for (FenceDependency& f : s.gpu_fences) {
                if (f.domain == dep.domain) {
                    f.required_epoch = std::max(f.required_epoch, fence);
                    found = true;
                }
            }
            if (!found) {
                s.gpu_fences.push_back(dep);
            }
            ++s.write_serial;
            s.cpu_dirty = false;  // the GPU's write replaces what the CPU had
        }
    }
    // A GPU-owned subresource whose host state these lists change: its readback waits for them too (only the
    // queues that wrote it or changed its state since the GPU took it, never all queues). A readback already under
    // way did not wait for them: its result is not taken (write_serial), and the one that follows waits.
    for (const SubresourceAccess& u : state_changes) {
        Texture* t = im.find_texture(u.texture);
        if (t == nullptr || t->memory_gone) {
            continue;
        }
        for (std::uint32_t i = 0; i < t->subs.size(); ++i) {
            Sub& s = t->subs[i];
            if ((u.subresource != kAllSubresources && u.subresource != i) || !s.gpu_owned) {
                continue;
            }
            const auto f = std::find_if(s.gpu_fences.begin(), s.gpu_fences.end(),
                                        [&](const FenceDependency& d) { return d.domain == dep.domain; });
            if (f == s.gpu_fences.end()) {
                s.gpu_fences.push_back(dep);
            } else {
                f->required_epoch = std::max(f->required_epoch, fence);
            }
            ++s.write_serial;
        }
    }
    im.flush(b);
    if (!tickets.empty()) {
        im.apply_claims(tickets);
    }
}

bool ConsoleCoherency::handle_fault(std::uintptr_t address) noexcept {
    return impl_->fault(address);
}

bool ConsoleCoherency::prepare_cpu_access(std::uintptr_t address, std::uint64_t size, CpuAccess access) noexcept {
    try {
        Impl& im = *impl_;
        if (size == 0) {
            return true;
        }
        Impl::Lock lk(im);
        const std::uintptr_t first = std::max(address & ~kPageMask, im.lo.load());
        const std::uintptr_t end = std::min<std::uintptr_t>(address + size, im.hi.load());
        std::vector<BackingPage> owned;
        for (std::uintptr_t page = first; page < end; page += kCoherencyPage) {
            const auto v = im.views.find(page);
            if (v == im.views.end()) {
                continue;
            }
            const Page* p = im.find_page(v->second);
            if (p != nullptr && (p->gpu_owned > 0 || p->syncing)) {
                owned.push_back(v->second);
            }
        }
        bool ok = true;
        if (!owned.empty()) {
            ++im.c.cpu_access_prepared;
            ok = im.synchronise(lk, std::move(owned));
        }
        if (access == CpuAccess::Write) {
            // The host API is about to write: every texture on these pages changes (whatever the change source
            // can see of a kernel write).
            for (std::uintptr_t page = first; page < end; page += kCoherencyPage) {
                const auto v = im.views.find(page);
                if (v == im.views.end()) {
                    continue;
                }
                if (Page* p = im.find_page(v->second); p != nullptr) {
                    for (const SubRef r : p->subs) {
                        if (Sub* s = im.find_sub(r); s != nullptr) {
                            im.mark_cpu_write(*s);
                        }
                    }
                }
            }
        }
        return ok;
    } catch (...) {
        return false;
    }
}

void ConsoleCoherency::memory_released(std::uintptr_t address, std::uint64_t size) {
    Impl& im = *impl_;
    im.layout_epoch.fetch_add(1, std::memory_order_acq_rel);
    Impl::Lock lk(im);
    const std::uintptr_t end = address + size;
    // The range's views leave the maps (left no-access: they are being freed). Their claims end (the runtime
    // would end them with the memory; ended here they also end if the release fails).
    const std::uintptr_t first = std::max(address & ~kPageMask, im.lo.load());
    const std::uintptr_t stop = std::min<std::uintptr_t>(end, im.hi.load());
    std::vector<std::uintptr_t> claimed;
    for (std::uintptr_t page = first; page < stop; page += kCoherencyPage) {
        const auto v = im.views.find(page);
        if (v == im.views.end()) {
            continue;
        }
        if (Page* p = im.find_page(v->second); p != nullptr) {
            std::erase(p->views, page);
        }
        im.views.erase(v);
        im.saved_protection.erase(page);
        if (const auto cl = im.claims.find(page); cl != im.claims.end()) {
            if (cl->second.state == Impl::ViewClaim::Claimed) {
                claimed.push_back(page);
            }
            im.claims.erase(cl);  // a claim being made is ended by its claimer (finish_claims)
        }
        if (im.changes) {
            im.changes->unwatch(page, kCoherencyPage);
        }
    }
    for_runs(claimed, [&](std::uintptr_t start, std::uint64_t bytes) { (void)im.unclaim_raw(start, bytes); });
    std::vector<CoherencyTexture> gone;
    for (auto& [h, t] : im.textures) {
        if (t.address < end && address < t.address + t.span) {
            t.memory_gone = true;
            gone.push_back(h);
        }
    }
    // GPU-owned data seen through no other view is dropped unread; data another view (or the host's) still
    // shows is synchronised through it.
    std::vector<BackingPage> visible;
    ProtectBatch b;
    for (const CoherencyTexture h : gone) {
        Texture& t = *im.find_texture(h);
        for (std::uint32_t i = 0; i < t.subs.size(); ++i) {
            Sub& s = t.subs[i];
            if (!s.gpu_owned || s.syncing) {
                continue;
            }
            bool seen = false;
            for (const Segment& seg : s.segs) {
                const Page& p = im.pages[seg.backing];
                seen = seen || p.host_view != nullptr || !p.views.empty();
            }
            if (seen) {
                for (const Segment& seg : s.segs) {
                    visible.push_back(seg.backing);
                }
            } else {
                im.drop_gpu_data(SubRef{h, i}, s, b);
            }
        }
    }
    im.flush(b);
    if (!visible.empty()) {
        (void)im.synchronise(lk, std::move(visible));
    }
    for (const CoherencyTexture h : gone) {
        im.maybe_retire(h);
    }
}

void ConsoleCoherency::memory_mapped(std::uintptr_t address, std::uint64_t size) {
    Impl& im = *impl_;
    im.layout_epoch.fetch_add(1, std::memory_order_acq_rel);
    if (size == 0 || !im.resolver.backing_of) {
        return;
    }
    {
        Impl::Lock lk(im);
        if (im.pages.empty()) {
            return;
        }
    }
    // The backing of the new views, with no lock held (the resolver may take the runtime's memory lock).
    std::vector<std::pair<std::uintptr_t, BackingPage>> mapped;
    const std::uintptr_t end = address + size;
    for (std::uintptr_t page = address & ~kPageMask; page < end; page += kCoherencyPage) {
        BackingPage bp{};
        if (im.resolver.backing_of(page, bp)) {
            mapped.emplace_back(page, bp);
        }
    }
    Impl::Lock lk(im);
    // A page being synchronised has its views' protection in flux: wait for it to end.
    for (bool busy = true; busy;) {
        busy = false;
        for (const auto& [page, bp] : mapped) {
            const Page* p = im.find_page(bp);
            busy = busy || (p != nullptr && p->syncing);
        }
        if (busy) {
            lk.wait();
        }
    }
    std::vector<std::uintptr_t> close;
    std::vector<Impl::ClaimTicket> tickets;
    for (const auto& [page, bp] : mapped) {
        Page* p = im.find_page(bp);
        if (p == nullptr || std::find(p->views.begin(), p->views.end(), page) != p->views.end()) {
            continue;
        }
        p->views.push_back(page);
        im.views.insert_or_assign(page, bp);
        if (im.changes) {
            im.changes->watch(page, kCoherencyPage);
        }
        im.widen(page);
        if (p->closed) {
            if (im.with_claims() && !im.claims.contains(page) && !im.saved_protection.contains(page)) {
                const std::uint64_t serial = ++im.next_claim;
                im.claims.emplace(page, Impl::ClaimState{Impl::ViewClaim::Claiming, false, serial});
                tickets.push_back(Impl::ClaimTicket{page, serial, false});
            } else {
                close.push_back(page);
            }
        }
    }
    im.close_pages(close);
    if (!tickets.empty()) {
        lk.release();
        const Impl::ClaimCost cost = im.make_claims(tickets);
        lk.acquire();
        im.finish_claims(tickets, cost);
        // Refused: protected as without claims.
        for (const Impl::ClaimTicket& t : tickets) {
            const auto it = im.claims.find(t.view);
            const Page* p = im.page_of_view(t.view);
            if (it != im.claims.end() && it->second.serial == t.serial && it->second.state == Impl::ViewClaim::Refused &&
                p != nullptr && p->closed && !im.saved_protection.contains(t.view)) {
                close.push_back(t.view);
            }
        }
        im.close_pages(close);
        im.apply_claims(tickets);
    }
}

void ConsoleCoherency::poll() {
    Impl::Lock lk(*impl_);
    impl_->poll_locked();
}

ConsoleCoherencyCounters ConsoleCoherency::counters() const noexcept {
    Impl::Lock lk(*impl_);
    ConsoleCoherencyCounters c = impl_->c;
    if (impl_->changes) {
        impl_->changes->watch_routes(c.pages_write_watched, c.pages_hashed);
    }
    return c;
}

bool ConsoleCoherency::gpu_owned(CoherencyTexture texture, std::uint32_t subresource) const {
    Impl::Lock lk(*impl_);
    const Sub* s = impl_->find_sub(SubRef{texture, subresource});
    return s != nullptr && s->gpu_owned;
}

bool ConsoleCoherency::cpu_dirty(CoherencyTexture texture, std::uint32_t subresource) const {
    Impl::Lock lk(*impl_);
    const Sub* s = impl_->find_sub(SubRef{texture, subresource});
    return s != nullptr && s->cpu_dirty;
}

core::Result<memory::CoherencyResourceState> ConsoleCoherency::tracker_state(CoherencyTexture texture,
                                                                            std::uint32_t subresource) const {
    Impl::Lock lk(*impl_);
    const Sub* s = impl_->find_sub(SubRef{texture, subresource});
    if (s == nullptr) {
        return std::unexpected(error(core::ErrorCategory::InvalidArgument, "unknown title texture"));
    }
    return impl_->tracker.snapshot(s->id);
}

std::size_t ConsoleCoherency::texture_count() const {
    Impl::Lock lk(*impl_);
    return impl_->textures.size();
}

std::size_t ConsoleCoherency::protected_page_count() const {
    Impl::Lock lk(*impl_);
    std::size_t n = 0;
    for (const auto& [bp, p] : impl_->pages) {
        n += p.closed ? 1u : 0u;
    }
    return n;
}

}  // namespace pz::abi::console_gpu
