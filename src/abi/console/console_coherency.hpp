// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Ownership-aware, on-demand coherency between the title's CPU and the host GPU for the textures a title keeps
// in its own memory (console_resources.cpp TitleTexture). State lives in memory::CoherencyTracker (one tracker
// resource per subresource, so that versions, dirty ranges and transfers are exact per subresource) and the
// provider's host queues are completion domains of a memory::RetirementManager (epoch = fence value). The
// provider supplies the transfers (detile + upload, readback + tile) and the fences; this component decides
// when they are needed and when they are complete:
//   - CPU -> GPU: a CPU change of a subresource (a CpuChangeSource harvest, or note_cpu_write) makes it
//     CPU-dirty; before a submission that reads it (or writes part of it) it is uploaded once, and the
//     submitting queue waits for that upload's fence. A synchronised subresource is not uploaded again.
//   - GPU -> CPU: after a submission that writes a subresource, the GPU owns it: it is not uploaded over and
//     every view of its backing pages is made no-access (each page's own protection is remembered and given
//     back). The first CPU access faults (or prepare_cpu_access is called); only the fences of that
//     subresource's writes are waited for, it is read back into memory, the pages get their protection back
//     and the CPU owns it.
//   - Aliases: a submission that reads a texture whose bytes another, GPU-owned texture shares first has that
//     data read back into memory; the texture read then counts as CPU-changed and is uploaded (only those
//     bytes' subresources, only when read).
// Protection state is kept per BACKING page (resolver: address -> backing identity and every view of it), so
// physical-page aliases are protected, unprotected and synchronised together.
// Thread-safe. Lock order and the deadlock argument are at the top of console_coherency.cpp.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/memory/coherency_model.hpp"
#include "pz/memory/retirement_manager.hpp"

namespace pz::abi::console_gpu {

inline constexpr std::uint64_t kCoherencyPage = 4096;

// One page of backing memory: an allocation or section identity and the page's offset in it.
struct BackingPage {
    std::uint64_t backing{0};
    std::uint64_t offset{0};
    friend constexpr bool operator==(const BackingPage&, const BackingPage&) = default;
};

// address -> backing identity and all of its alias views, and (optionally) the runtime's claims on title pages.
// backing_of, views_of, host_view and claim are called only with no lock of the component held and never from
// the exception handler (they may take the runtime's memory lock); release_host_view and unclaim may be called
// with the component's lock held, also on a faulting thread (they may take only a leaf lock that is never held
// while title memory is touched). The LOCK ORDER block of console_coherency.cpp says why.
struct BackingResolver {
    // The backing page under one page of address space. False: unknown (treated as private memory).
    std::function<bool(std::uintptr_t page, BackingPage& out)> backing_of;
    // Every page of address space the backing page is mapped at (the page asked about among them).
    std::function<void(const BackingPage& page, std::vector<std::uintptr_t>& views)> views_of;
    // Optional: a mapping of the backing page that is never protected (the host's own view). When every page
    // of a synchronisation has one, the readback is written through it while the title's views stay
    // no-access, so no other thread can see partly written data.
    std::function<std::uint8_t*(const BackingPage& page)> host_view;
    // Optional: the component no longer uses the pointer host_view gave for this backing page (once per non-null
    // host_view answer).
    std::function<void(const BackingPage& page, std::uint8_t* view)> release_host_view;
    // Optional, both or neither (GuestProcessServices::claim_guest_memory / unclaim_guest_memory): with them a
    // page is claimed before the component makes it no-access, so the title keeps seeing its own protection
    // (its VirtualQuery, its VirtualProtect change only the protection the runtime remembers), and opening it
    // ends the claim, which gives the page the protection the title sees then. claim false: nothing is claimed
    // (the runtime does not know the memory, or a partial claim was ended again); such a page is protected as
    // without claims (its protection remembered here).
    std::function<bool(std::uintptr_t address, std::uint64_t size)> claim;
    std::function<bool(std::uintptr_t address, std::uint64_t size)> unclaim;
};

// Plain private memory: a page is its own backing and its only view.
[[nodiscard]] BackingResolver private_memory_resolver();

// Source of the title's CPU writes, per backing allocation ("pages written since the last harvest"). Used only
// under the component's lock (it needs no lock of its own). One harvest feeds every texture and alias on the
// pages it reports.
class CpuChangeSource {
public:
    virtual ~CpuChangeSource() = default;
    // Ranges are page-aligned and reference-counted by the caller's watch / unwatch pairs.
    virtual void watch(std::uintptr_t address, std::uint64_t size) = 0;
    virtual void unwatch(std::uintptr_t address, std::uint64_t size) = 0;
    // Appends the watched pages in [address, address + size) written since their last harvest (size 0:
    // every watched page). A page for which readable(page) is false is not read (no-access to the CPU now);
    // a source that must read memory keeps its state for a later harvest.
    virtual void harvest(std::uintptr_t address, std::uint64_t size,
                         const std::function<bool(std::uintptr_t)>& readable, std::vector<std::uintptr_t>& written) = 0;
    // The component itself rewrote these pages (a readback): their contents are not a title write. Called
    // while the pages may still be no-access to the title: contents(page) gives a readable copy of a page's
    // bytes (the host's view of it, or the page itself when it is open).
    using PageContents = std::function<const std::uint8_t*(std::uintptr_t page)>;
    virtual void rebaseline(std::uintptr_t address, std::uint64_t size, const PageContents& contents) = 0;
    // How the pages watched so far were watched (a page counted once per first watch): by the kernel's write
    // watch, by a contents hash. Sources that do not tell leave both alone.
    virtual void watch_routes(std::uint64_t& write_watched, std::uint64_t& hashed) const noexcept {
        (void)write_watched;
        (void)hashed;
    }
};

// Write watch: memory reserved with MEM_WRITE_WATCH. One harvest-and-reset per run of watched pages in one
// allocation. watch() of memory that cannot be watched is refused (returns false from can_watch).
class WriteWatchChangeSource final : public CpuChangeSource {
public:
    WriteWatchChangeSource();
    ~WriteWatchChangeSource() override;
    [[nodiscard]] static bool can_watch(std::uintptr_t address, std::uint64_t size) noexcept;
    void watch(std::uintptr_t address, std::uint64_t size) override;
    void unwatch(std::uintptr_t address, std::uint64_t size) override;
    void harvest(std::uintptr_t address, std::uint64_t size, const std::function<bool(std::uintptr_t)>& readable,
                 std::vector<std::uintptr_t>& written) override;
    void rebaseline(std::uintptr_t address, std::uint64_t size, const PageContents& contents) override;

private:
    struct State;
    std::unique_ptr<State> state_;
};

// Contents hash per page, for memory that cannot be watched (section views, memory not reserved for watching).
class HashChangeSource final : public CpuChangeSource {
public:
    using HashFn = std::function<std::uint64_t(std::span<const std::uint8_t>)>;
    explicit HashChangeSource(HashFn hash);
    ~HashChangeSource() override;
    void watch(std::uintptr_t address, std::uint64_t size) override;
    void unwatch(std::uintptr_t address, std::uint64_t size) override;
    void harvest(std::uintptr_t address, std::uint64_t size, const std::function<bool(std::uintptr_t)>& readable,
                 std::vector<std::uintptr_t>& written) override;
    void rebaseline(std::uintptr_t address, std::uint64_t size, const PageContents& contents) override;

private:
    struct State;
    std::unique_ptr<State> state_;
};

// Write watch where the memory allows it, else the hash (decided per watched range when it is first watched).
[[nodiscard]] std::unique_ptr<CpuChangeSource> make_change_source(HashChangeSource::HashFn hash);

using CoherencyQueue = std::uint32_t;    // a completion domain; from register_queue
using CoherencyTexture = std::uint64_t;  // from register_texture; 0 is none

inline constexpr std::uint32_t kAllSubresources = 0xffffffffu;

struct UploadRequest {
    void* host{nullptr};  // the provider's texture (register_texture's `host`)
    std::uint32_t subresource{0};
    std::uint64_t offset{0};                        // of the subresource in the texture's memory
    std::span<const std::uint8_t> texture_memory{};  // the texture's whole span of title memory
};

// The outcome of a CPU wait for one fence value of one queue.
enum class FenceWait : std::uint8_t {
    Reached,
    Failed,
    // The queue cannot get there until a CPU thread signals a fence the queue waits on (possibly the waiting
    // thread itself): the GPU write has not run. The CPU is given the memory as it is (what the console's memory
    // holds before that write lands); the subresource stays GPU-pending and its pages close again once the
    // write completed (poll). Counted (stalled_waits); never an unbounded wait.
    Stalled,
};

// The provider's transfers. None is called with the component's lock held, except completed_fence, which
// must therefore be lock-free (ID3D12Fence::GetCompletedValue). wait_fence and readback run on a faulting
// thread: they may only take provider locks that are never held while touching title memory or while calling
// into this component (a dedicated readback lock, not the upload or device lock).
struct CoherencyTransfers {
    std::function<std::uint64_t(CoherencyQueue)> completed_fence;
    std::function<FenceWait(CoherencyQueue, std::uint64_t)> wait_fence;  // CPU wait for one fence value of one queue
    // Detile + copy the subresources into their host textures on the upload queue. Returns the upload queue's
    // fence value that marks their completion, 0 on failure (nothing is assumed uploaded).
    std::function<std::uint64_t(std::span<const UploadRequest>)> upload;
    // Read one subresource of the host texture back and tile it into `range` (the subresource's bytes of the
    // texture's memory, from `offset` in it; bytes of `range` that are not the subresource's keep their
    // contents). Synchronous: the data is in `range` when it returns. It may first wait (as wait_fence does, with
    // no lock held) for GPU work on the subresource submitted after the component looked; such work reached the
    // component first (after_submission), so the component drops this result and synchronises again.
    std::function<bool(void* host, std::uint32_t subresource, std::uint64_t offset, std::span<std::uint8_t> range)>
        readback;
};

struct CoherencySubresource {
    std::uint64_t offset{0};  // in the texture's span
    std::uint64_t size{0};
};

struct CoherencyTextureDesc {
    std::uintptr_t address{0};
    std::uint64_t span{0};
    std::vector<CoherencySubresource> subresources{};
    bool gpu_writable{false};  // render target / depth / unordered access (copy destinations may still be written)
};

struct SubresourceAccess {
    CoherencyTexture texture{0};
    std::uint32_t subresource{kAllSubresources};
    bool overwrites{false};  // a write that replaces the whole subresource: its earlier contents are not needed
};

struct SubmissionAccess {
    bool reads_all_textures{false};  // the lists may read any live title texture (bindless)
    std::span<const SubresourceAccess> reads{};
    std::span<const SubresourceAccess> writes{};
};

// What the submitting queue waits for before its lists run: one value of the upload queue (0: nothing).
struct UploadWait {
    CoherencyQueue queue{0};
    std::uint64_t value{0};
};

enum class CpuAccess : std::uint8_t { Read, Write };

struct ConsoleCoherencyCounters {
    std::uint64_t uploads{0};            // subresources uploaded
    std::uint64_t bytes_uploaded{0};
    std::uint64_t uploads_avoided{0};    // subresources a submission depended on that were already synchronised
    std::uint64_t upload_ns{0};
    std::uint64_t readbacks{0};          // subresources read back into memory
    std::uint64_t bytes_read_back{0};
    std::uint64_t readbacks_avoided{0};  // GPU writes never read back (superseded by a later GPU write, or freed)
    std::uint64_t readback_ns{0};        // readback callbacks, including staging copies
    std::uint64_t fence_wait_ns{0};      // waits for GPU writes before a readback
    std::uint64_t fence_waits{0};
    std::uint64_t to_gpu_owned{0};       // ownership transitions CPU -> GPU (subresources)
    std::uint64_t to_cpu_owned{0};       // GPU -> CPU (synchronised by readback)
    std::uint64_t cpu_dirtied{0};        // synchronised -> CPU-dirty
    std::uint64_t cpu_synchronised{0};   // CPU-dirty -> synchronised (upload complete)
    std::uint64_t harvests{0};
    std::uint64_t harvest_ns{0};
    std::uint64_t pages_written{0};      // pages the change source reported
    std::uint64_t protection_changes{0}; // VirtualProtect calls, and unclaim calls (each gives a run back)
    std::uint64_t protect_ns{0};
    std::uint64_t claims{0};             // claim calls (BackingResolver::claim), before pages close
    std::uint64_t claim_ns{0};
    std::uint64_t claims_refused{0};     // pages the runtime did not claim (protected as without claims)
    std::uint64_t pages_write_watched{0};  // pages first watched through the kernel's write watch
    std::uint64_t pages_hashed{0};         // ... through a contents hash (memory write watch cannot cover)
    std::uint64_t faults{0};             // faults that started a synchronisation
    std::uint64_t fault_waits{0};        // faults resolved by another thread's synchronisation
    std::uint64_t cpu_access_prepared{0};  // prepare_cpu_access calls that synchronised something
    std::uint64_t stalled_waits{0};        // writes found stalled behind a CPU-signalled wait (FenceWait::Stalled)
    std::uint64_t alias_synchronisations{0};  // GPU-owned data read back because a submission read an alias of it
};

class ConsoleCoherency {
public:
    // install_fault_handler: register this instance with the process-wide vectored handler (first in the
    // chain, before the guest's own exception dispatch).
    ConsoleCoherency(CoherencyTransfers transfers, std::unique_ptr<CpuChangeSource> changes,
                     BackingResolver resolver = private_memory_resolver(), bool install_fault_handler = true);
    ~ConsoleCoherency();
    ConsoleCoherency(const ConsoleCoherency&) = delete;
    ConsoleCoherency& operator=(const ConsoleCoherency&) = delete;

    // A host queue (completion domain). The upload queue is one of them.
    [[nodiscard]] CoherencyQueue register_queue(memory::CompletionDomainType type);
    void set_upload_queue(CoherencyQueue queue) noexcept;

    // A texture at a title address. `host` is the provider's texture object: kept alive until the component
    // no longer needs it (released, and no GPU-owned data left, and its fences passed).
    [[nodiscard]] core::Result<CoherencyTexture> register_texture(const CoherencyTextureDesc& desc,
                                                                  std::shared_ptr<void> host);
    // The title released the texture. A texture released while the GPU owns some of it keeps its host texture
    // until the CPU touches the memory (then synchronise), the memory is freed, or another texture is made
    // over it (synchronised at the next submission).
    void release_texture(CoherencyTexture texture);

    // A CPU change found by other means than the change source.
    void note_cpu_write(CoherencyTexture texture, std::uint32_t subresource = kAllSubresources);

    // Before ExecuteCommandLists: harvests CPU changes, uploads what the submission depends on (synchronising
    // GPU-owned pages first where an upload must read them) and answers what the queue must wait for.
    [[nodiscard]] core::Result<UploadWait> before_submission(CoherencyQueue queue, const SubmissionAccess& access);
    // The written subresources become GPU-owned until `queue` reaches `fence`. The provider calls it before the
    // lists run (ExecuteCommandLists), with the value the queue signals after them: from then on no submission
    // uploads over the GPU's data and the CPU's first access waits for that value. A fault that waits for it before
    // the Signal is issued waits for the submitting thread, which must therefore reach the Signal without waiting
    // for this component, the runtime's memory lock or a fault (console_coherency.cpp LOCK ORDER, S). Values of one
    // queue may arrive in any order (per queue and subresource the highest counts); the provider gives them in
    // the order the queue signals them. `state_changes`: subresources whose host state the lists change (a
    // transition) without a known write; one the GPU owns is read back only once `queue` reached `fence` as well,
    // so that the readback's own transition never overlaps a list that changes that state. A readback of it under
    // way when they come is not taken (the next synchronisation waits for them).
    void after_submission(CoherencyQueue queue, std::uint64_t fence, std::span<const SubresourceAccess> writes,
                          std::span<const SubresourceAccess> state_changes = {});

    // The fault entry point (the vectored handler calls it): true if the address was GPU-owned memory now
    // synchronised (resume the access), false if not this component's.
    [[nodiscard]] bool handle_fault(std::uintptr_t address) noexcept;
    // Shared host-API entry point: before a host API reads or writes guest memory on the title's behalf (kernel
    // calls into no-access memory fail without a fault). Synchronises GPU-owned data under the range; a write
    // also marks the textures there CPU-dirty. False if a synchronisation failed.
    [[nodiscard]] bool prepare_cpu_access(std::uintptr_t address, std::uint64_t size, CpuAccess access) noexcept;
    // The title is about to free (or unmap) this range: GPU-owned data only there is dropped unread; data
    // still visible through another view is synchronised first.
    void memory_released(std::uintptr_t address, std::uint64_t size);
    // Physical pages were mapped at this range: a backing page the component knows that is mapped here now has
    // a new view, which joins the page's views (and is made no-access if the page is).
    void memory_mapped(std::uintptr_t address, std::uint64_t size);

    // Completes finished transfers and retirements.
    void poll();

    [[nodiscard]] ConsoleCoherencyCounters counters() const noexcept;
    [[nodiscard]] bool gpu_owned(CoherencyTexture texture, std::uint32_t subresource) const;
    [[nodiscard]] bool cpu_dirty(CoherencyTexture texture, std::uint32_t subresource) const;
    [[nodiscard]] core::Result<memory::CoherencyResourceState> tracker_state(CoherencyTexture texture,
                                                                            std::uint32_t subresource) const;
    [[nodiscard]] std::size_t texture_count() const;
    [[nodiscard]] std::size_t protected_page_count() const;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

}  // namespace pz::abi::console_gpu
