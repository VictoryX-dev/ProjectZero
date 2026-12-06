// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-063 / ADR-064: console command queues, command allocators and command lists over host D3D12
// objects of the console device's host device.
//
// Layouts, creation and slot order follow ReVIctory (https://github.com/ReTerryDavis/ReVIctory,
// GPL-3.0-or-later, commit 22c60db): crates/victory-gpu/src/queue.rs (`Queue`, `QueueDesc`,
// `QueueDescX`, `create`, `create_x`, `METHODS`, QUEUE_SLOTS), crates/victory-gpu/src/list.rs
// (`Allocator`, `List`, `ListDesc`, `create_allocator`, `create_list`, `create_list_x`,
// ALLOCATOR_FUNCTIONS, `METHODS` / `MORE_METHODS`) and crates/victory-gpu/src/device.rs (the device
// slots 0x40, 0x48, 0x60, 0x180, 0x248). Adapted to C++ for this runtime; no file of that project is
// copied.
//
// Two queue and list layouts are served, as in ReVIctory: the older ("2020-era") ones, and the newer
// ones of a device created as ID3D12Device11 (device.rs `NEWER`: the creation interface is the only sign
// of them). In the newer queue the methods from Signal on sit two slots later (queue.rs `newer_slot`,
// NEWER_FUNCTIONS); in the newer list those from 0x1d8 on (list.rs `newer_slot`, NEWER_LIST_FUNCTIONS:
// ExecuteIndirect at 0x1e8). Each layout is a table over the same methods. Of the methods only the newer
// layouts have, the queue's two markers (0x70 / 0x78) are served; the list's sample mask (0x470) and
// enhanced barrier groups (0x490) are recorded gaps (a per-pixel coverage mask and layout-based barriers
// this runtime does not translate). Left out, as ReVIctory
// states them from a console SDK header, which this project does not use: the queue's WaitX slot and
// the list's bottom-of-pipe writes, waits for memory values and upload allocation.
//
// Execution: every method in scope forwards to the host object at once (ExecuteCommandLists runs the
// host lists on the host queue, Signal / Wait are host queue signals / waits on the console fence's
// host fence). A completion thread moves the console fence's inline value when the host GPU reaches a
// queue signal and sets the guest events waiting for it. Every other slot fails with E_NOTIMPL and is
// recorded once per slot, like the device's.

#include "console_internal.hpp"

#include <cstdio>
#include <new>

namespace pz::abi::console_gpu {

namespace detail {

namespace {

// ---- interface identifiers (public d3d12.h values, as queue.rs and list.rs list them) -------------

// ID3D12CommandQueue, then the device child's (queue.rs QUEUE_IIDS).
constexpr std::array<GUID, 4> kQueueIids = {{
    {0x0ec870a6u, 0x5d7eu, 0x4c22u, {0x8cu, 0xfcu, 0x5bu, 0xaau, 0xe0u, 0x76u, 0x16u, 0xedu}},
    kPageableIids[0],
    kPageableIids[1],
    kPageableIids[2],
}};
// ID3D12CommandAllocator, then the device child's (list.rs ALLOCATOR_IIDS).
constexpr std::array<GUID, 4> kAllocatorIids = {{
    {0x6102dee4u, 0xaf59u, 0x4b09u, {0xb9u, 0x99u, 0xb4u, 0x4du, 0x73u, 0xf0u, 0x9bu, 0x24u}},
    kPageableIids[0],
    kPageableIids[1],
    kPageableIids[2],
}};
// The list interfaces up to the console's ID3D12GraphicsCommandList6, then ID3D12DeviceChild and
// ID3D12Object (list.rs LIST_IIDS).
constexpr std::array<GUID, 10> kListIids = {{
    {0x7116d91cu, 0xe7e4u, 0x47ceu, {0xb8u, 0xc6u, 0xecu, 0x81u, 0x68u, 0xf4u, 0x37u, 0xe5u}},
    {0x5b160d0fu, 0xac1bu, 0x4185u, {0x8bu, 0xa8u, 0xb3u, 0xaeu, 0x42u, 0xa5u, 0xa4u, 0x55u}},
    {0x553103fbu, 0x1fe7u, 0x4557u, {0xbbu, 0x38u, 0x94u, 0x6du, 0x7du, 0x0eu, 0x7cu, 0xa7u}},
    {0x38c3e585u, 0xff17u, 0x412cu, {0x91u, 0x50u, 0x4fu, 0xc6u, 0xf9u, 0xd7u, 0x2au, 0x28u}},
    {0x6fda83a7u, 0xb84cu, 0x4e38u, {0x9au, 0xc8u, 0xc7u, 0xbdu, 0x22u, 0x01u, 0x6bu, 0x3du}},
    {0x8754318eu, 0xd3a9u, 0x4541u, {0x98u, 0xcfu, 0x64u, 0x5bu, 0x50u, 0xdcu, 0x48u, 0x74u}},
    {0x55050859u, 0x4024u, 0x474cu, {0x98u, 0xcfu, 0x64u, 0x5bu, 0x51u, 0xdcu, 0x48u, 0x74u}},
    {0xc3827890u, 0x4024u, 0x474cu, {0x98u, 0xcfu, 0x64u, 0x5bu, 0x51u, 0xdcu, 0x48u, 0x74u}},
    kPageableIids[1],
    kPageableIids[2],
}};

constexpr std::size_t kQueueSlots = 44u;      // queue.rs QUEUE_SLOTS
constexpr std::size_t kAllocatorSlots = 24u;  // list.rs ALLOCATOR_FUNCTIONS: Table<24>
constexpr std::size_t kListSlots = 160u;      // list.rs LIST_FUNCTIONS: Table<160>

// How long a queue may take to finish its work when it is released or the guest process ends.
constexpr DWORD kDrainTimeoutMs = 5000u;

}  // namespace

// ---- guest-visible layouts ------------------------------------------------------------------------

// queue.rs `QueueDesc` and `Queue`: console_internal.hpp (QueueDesc, QueueObject).

// queue.rs `QueueDescX`: an engine or pipe and a queue on it in place of priority and node mask.
struct QueueDescX {
    std::uint32_t kind;
    std::uint32_t flags;
    std::uint32_t engine_or_pipe;
    std::uint32_t queue;
};
static_assert(sizeof(QueueDescX) == 16);

// list.rs `ListDesc`: type, flags, node mask and barrier batch size.
struct ListDesc {
    std::uint32_t kind;
    std::uint32_t flags;
    std::uint32_t nodes;
    std::uint32_t barrier_batch;
};
static_assert(sizeof(ListDesc) == 16);

void note(const std::string& line) noexcept {
    if (Impl* const im = active(); im != nullptr) {
        im->note(line);
    }
}

std::pair<ULONG, bool> drop_ref(void* self) noexcept {
    auto& refs = header(self)->refs;
    std::uint32_t n = refs.load(std::memory_order_acquire);
    while (n != 0u && !refs.compare_exchange_weak(n, n - 1u, std::memory_order_acq_rel, std::memory_order_acquire)) {
    }
    if (n == 0u) {
        return {0u, false};
    }
    return {n - 1u, n == 1u};
}

// Lets go of the host objects an allocator's commands held. Caller holds mu.
void let_go_held_locked(AllocatorObject* a) noexcept {
    for (ID3D12DeviceChild* r : a->held) {
        r->Release();
    }
    a->held.clear();
}

namespace {

QueueObject* queue(void* self) noexcept {
    return static_cast<QueueObject*>(self);
}

AllocatorObject* allocator(void* self) noexcept {
    return static_cast<AllocatorObject*>(self);
}

ListObject* list(void* self) noexcept {
    return static_cast<ListObject*>(self);
}

// Waits (bounded) until the host GPU finished what `queues` were given. False on timeout or failure.
bool drain_host_queues(ID3D12Device* device, const std::vector<ID3D12CommandQueue*>& queues, DWORD timeout_ms) noexcept {
    if (device == nullptr || queues.empty()) {
        return true;
    }
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateFence(0u, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        return false;
    }
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (done == nullptr) {
        return false;
    }
    UINT64 n = 0u;
    for (ID3D12CommandQueue* q : queues) {
        if (q != nullptr) {
            (void)q->Signal(fence.Get(), ++n);
        }
    }
    const bool reached =
        SUCCEEDED(fence->SetEventOnCompletion(n, done)) && WaitForSingleObject(done, timeout_ms) == WAIT_OBJECT_0;
    if (reached) {
        CloseHandle(done);
    }
    // Otherwise the host may still set the event: the handle stays open.
    return reached;
}

// ---- completion of queue signals --------------------------------------------------------------------

// Moves the console fences whose host fences moved; drops the pending signals that were reached.
// Caller holds mu.
std::vector<HANDLE> settle_pending_locked(Impl* im) {
    std::vector<HANDLE> ready;
    for (auto it = im->pending.begin(); it != im->pending.end();) {
        const UINT64 now = it->host->GetCompletedValue();
        if (it->fence != nullptr) {
            auto r = fence_settle_locked(im, it->fence, now);
            ready.insert(ready.end(), r.begin(), r.end());
        }
        if (now >= it->value) {
            it = im->pending.erase(it);
        } else {
            ++it;
        }
    }
    return ready;
}

void completion_loop(Impl* im) noexcept {
    std::vector<ID3D12Fence*> fences;
    std::vector<UINT64> values;
    for (;;) {
        std::vector<HANDLE> ready;
        Impl::SetEventFn set_event = nullptr;
        exec::Win32ShimContext* shim_context = nullptr;
        fences.clear();
        values.clear();
        {
            std::lock_guard lk{im->mu};
            try {
                ready = settle_pending_locked(im);
                for (const auto& p : im->pending) {
                    fences.push_back(p.host.Get());
                    values.push_back(p.value);
                }
            } catch (...) {
                fences.clear();
                values.clear();
            }
            if (im->stopping) {
                break;
            }
            set_event = im->set_event;
            shim_context = im->shim_context;
        }
        if (set_event != nullptr && !ready.empty()) {
            // The guest's SetEvent looks its handle up through the calling thread's shim binding: this
            // thread takes the binding of the guest thread that asked for the events.
            exec::shim_internal::set_thread_active_context(shim_context);
            for (HANDLE h : ready) {
                (void)set_event(h);
            }
            exec::shim_internal::set_thread_active_context(nullptr);
        }
        // The pending host fences stay alive while this thread looks at them: only this thread and the
        // shutdown (after joining it) drop pending signals.
        DWORD timeout = INFINITE;
        if (!fences.empty()) {
            if (im->host1 == nullptr ||
                FAILED(im->host1->SetEventOnMultipleFenceCompletion(fences.data(), values.data(),
                                                                    static_cast<UINT>(fences.size()),
                                                                    D3D12_MULTIPLE_FENCE_WAIT_FLAG_ANY, im->fired))) {
                timeout = 1u;  // no host wait for any of several fences: look again shortly
            }
        }
        const HANDLE handles[2] = {im->wake, im->fired};
        (void)WaitForMultipleObjects(2u, handles, FALSE, timeout);
    }
}

// Starts the completion thread with the first queue signal. Caller holds mu.
HRESULT ensure_completer_locked(Impl* im) noexcept {
    if (im->completer.joinable()) {
        return S_OK;
    }
    if (im->wake == nullptr) {
        im->wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    if (im->fired == nullptr) {
        im->fired = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    if (im->wake == nullptr || im->fired == nullptr) {
        return HRESULT_FROM_WIN32(GetLastError());
    }
    try {
        im->completer = std::thread(&completion_loop, im);
    } catch (...) {
        return E_OUTOFMEMORY;
    }
    return S_OK;
}

// ---- the command queue (queue.rs) ------------------------------------------------------------------

HRESULT WINAPI queue_query_interface(void* self, const GUID* iid, void** out) noexcept {
    return answer(kQueue, iid, is_one_of(iid, kQueueIids) ? self : nullptr, out);
}

// The last reference: what the queue was given finishes first (bounded), then the host queue goes.
ULONG WINAPI queue_release(void* self) noexcept {
    const auto [left, last] = drop_ref(self);
    if (!last) {
        return left;
    }
    Impl* const im = active();
    if (im == nullptr) {
        return 0u;
    }
    QueueObject* const q = queue(self);
    {
        std::lock_guard lk{im->mu};
        const auto it = std::find(im->queues.begin(), im->queues.end(), q);
        if (it == im->queues.end()) {
            return 0u;
        }
        im->queues.erase(it);
        erase_private_data_locked(im, self);
    }
    bool drained = false;
    try {
        drained = drain_host_queues(im->host.Get(), {q->host}, kDrainTimeoutMs);
        if (!drained) {
            diagnose("d3d12_xs command queue Release: the host queue did not finish its work within 5 s");
        }
    } catch (...) {
    }
    // Its work done, its coherency domain goes back for the next queue (its fence's values go on there); the
    // queue waits it kept for stall detection go (they completed with it). A queue that did not finish keeps it.
    if (drained && q->coherency_fence != nullptr) {
        try {
            {
                std::lock_guard wl{im->wait_mu};
                std::erase_if(im->queue_waits,
                              [&](const Impl::QueueWaitRecord& w) { return w.domain == q->coherency_domain; });
            }
            std::lock_guard lk{im->mu};
            im->free_domains.push_back(
                Impl::FreeDomain{q->coherency_domain, q->coherency_fence, q->coherency_value, q->coherency_owed});
        } catch (...) {
        }
    }
    if (q->host != nullptr) {
        q->host->Release();
    }
    delete q;
    return 0u;
}

// queue.rs `execute`: here the host lists run on the host queue at once (not waited for), after the uploads
// of the title's textures whose memory changed (texture.rs: before a submission samples them). A submission
// naming an object that is not a closed console list of the queue's type is not run, and recorded.
void submit(void* self, UINT count, void* const* lists) noexcept {
    Impl* const im = active();
    if (im == nullptr || lists == nullptr || count == 0u) {
        return;
    }
    QueueObject* const q = queue(self);
    std::vector<ID3D12CommandList*> host_lists;
    std::vector<SubresourceAccess> writes;
    std::vector<TitleListRecord::State> states;
    // The coherent title textures' subresources the lists write or re-state (TitleTexture::gpu_users).
    std::vector<std::pair<std::shared_ptr<TitleTexture>, std::uint32_t>> users;
    const char* refused = nullptr;
    try {
        host_lists.reserve(count);
        std::lock_guard lk{im->mu};
        bool draws = false;
        for (UINT i = 0; i < count && refused == nullptr; ++i) {
            if (!holds(im->lists, lists[i])) {
                refused = "an object that is not a console command list";
            } else if (!list(lists[i])->closed) {
                refused = "a command list that is not closed";
            } else if (list(lists[i])->kind != q->kind) {
                refused = "a command list of another type than the queue";
            } else {
                const ListObject* const l = list(lists[i]);
                host_lists.push_back(l->host);
                writes.insert(writes.end(), l->title.writes.begin(), l->title.writes.end());
                states.insert(states.end(), l->title.states.begin(), l->title.states.end());
                draws = draws || l->title.draws;
            }
        }
        // A draw or dispatch may write every texture in the title's memory it has an unordered access view of.
        for (const auto& [address, r] : im->title_textures) {
            if (draws && r->title != nullptr && r->title->unordered_views && r->title->gpu_writable &&
                r->title->coherency != 0u) {
                writes.push_back(SubresourceAccess{r->title->coherency, kAllSubresources, false});
            }
        }
        // The coherent title textures the lists write, as host objects (TitleTexture::gpu_users).
        if (!writes.empty()) {
            for (const auto& [address, r] : im->title_textures) {
                const std::shared_ptr<TitleTexture>& t = r->title;
                if (t == nullptr || t->coherency == 0u) {
                    continue;
                }
                for (const SubresourceAccess& w : writes) {
                    const std::uint32_t sub =
                        w.subresource == kAllSubresources ? D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES : w.subresource;
                    if (w.texture == t->coherency &&
                        std::find(users.begin(), users.end(), std::pair{t, sub}) == users.end()) {
                        users.emplace_back(t, sub);
                    }
                }
            }
        }
    } catch (...) {
        refused = "out of memory";
    }
    if (refused != nullptr) {
        note(std::string{"d3d12_xs command queue ExecuteCommandLists: "} + refused + " (submission not run)");
        return;
    }
    // A queue without a coherency domain (every one was in use when it was made) cannot tell the component when
    // its writes complete: lists that write or re-state a coherent texture in the title's memory are not run
    // rather than leave the title's memory and the host texture to disagree unseen.
    if (im->coherency != nullptr && q->coherency_fence == nullptr &&
        (!writes.empty() || std::any_of(states.begin(), states.end(), [&](const TitleListRecord::State& s) {
             return s.texture->coherency != 0u && (s.use != TitleListRecord::Use::Touch ||
                                                   q->kind == static_cast<std::uint32_t>(D3D12_COMMAND_LIST_TYPE_COPY));
         }))) {
        note("d3d12_xs command queue ExecuteCommandLists: lists that write or re-state a texture in the title's own "
             "memory on a queue without a completion domain of the title-texture coherency (submission not run)");
        return;
    }
    // Textures in the title's own memory the lists may read (any live one: views are bound through descriptor
    // tables) whose memory the CPU changed are uploaded first, and the queue waits for their upload only
    // (console_coherency.hpp; im->coherency lives from device creation to shut_down, with no guest thread).
    if (im->stall_seen.load(std::memory_order_relaxed) && !im->stall_noted.exchange(true)) {
        note("d3d12_xs: the CPU touched a texture in the title's own memory the GPU writes in work held behind a queue "
             "wait for a CPU signal: it was given the memory as it was (the write had not run); read back once it ran");
    }
    ConsoleCoherency* const coherency = im->coherency.get();
    if (coherency != nullptr) {
        SubmissionAccess access;
        access.reads_all_textures = true;
        access.writes = writes;
        const auto wait = coherency->before_submission(q->coherency_domain, access);
        ID3D12Fence* const upload = wait.has_value() && wait->value != 0u && wait->queue < Impl::kCoherencyDomains
                                        ? im->coherency_fences[wait->queue].load(std::memory_order_acquire)
                                        : nullptr;
        if (!wait.has_value() || (wait->value != 0u && (upload == nullptr || FAILED(q->host->Wait(upload, wait->value))))) {
            note("d3d12_xs command queue ExecuteCommandLists: the upload of a texture in the title's own memory could "
                 "not be made (submission not run)");
            return;
        }
    }
    // From here to the queue's coherency fence, one submission of this queue at a time (submit_mu): the component
    // is told the textures the lists write, and the fence value that completes them, BEFORE the lists run - so no
    // submission (on any queue) finds them CPU-owned meanwhile and uploads over the GPU's write, and no CPU access
    // reads their memory unsynchronised - then the host states the lists leave them in (TitleTexture::states), the
    // lists, and the Signal of that value. The values reach the component in the order the queue signals them.
    // submit_mu is taken by submissions only (never by a transfer callback or the fault path); between
    // after_submission and the Signal this thread takes only title_state_mu, whose holders never wait for the
    // component, the runtime's memory lock or a fault (console_coherency.cpp LOCK ORDER, S).
    // The subresources of coherent title textures whose host state the lists change: a GPU-owned one's readback waits
    // for this submission too, so that its transition never overlaps a list that changes the state (a copy queue's
    // lists change the state of everything they touch: it decays to COMMON).
    const bool copy_queue = q->kind == static_cast<std::uint32_t>(D3D12_COMMAND_LIST_TYPE_COPY);
    std::vector<SubresourceAccess> changed;
    try {
        for (const TitleListRecord::State& s : states) {
            if (s.texture->coherency != 0u && (copy_queue || s.use != TitleListRecord::Use::Touch)) {
                changed.push_back(SubresourceAccess{s.texture->coherency,
                                                    s.subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES
                                                        ? kAllSubresources
                                                        : s.subresource,
                                                    false});
                if (std::find(users.begin(), users.end(), std::pair{s.texture, s.subresource}) == users.end()) {
                    users.emplace_back(s.texture, s.subresource);
                }
            }
        }
    } catch (...) {
        note("d3d12_xs command queue ExecuteCommandLists: out of memory (submission not run)");
        return;
    }
    bool signal_failed = false;
    bool readback_wait_failed = false;
    try {
        std::lock_guard ql{q->submit_mu};
        std::uint64_t fence_value = 0;
        if (coherency != nullptr && (!writes.empty() || !changed.empty()) && q->coherency_fence != nullptr) {
            fence_value = q->coherency_value + 1u;
            try {
                coherency->after_submission(q->coherency_domain, fence_value, writes, changed);
            } catch (...) {
            }
        }
        std::lock_guard sl{im->title_state_mu};
        // In recording order (D3D12 implicit promotion and decay; TitleListRecord::Use): a barrier sets the state;
        // a copy into a texture in COMMON promotes it to COPY_DEST, which lasts on a direct or compute queue; on a
        // copy queue everything the lists touched is COMMON once they ran.
        const auto apply = [](const TitleListRecord::State& s, auto&& change) {
            auto& st = s.texture->states;
            if (s.subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) {
                for (D3D12_RESOURCE_STATES& one : st) {
                    change(one);
                }
            } else if (s.subresource < st.size()) {
                change(st[s.subresource]);
            }
        };
        for (const TitleListRecord::State& s : states) {
            apply(s, [&](D3D12_RESOURCE_STATES& st) {
                if (s.use == TitleListRecord::Use::Barrier) {
                    st = s.after;
                } else if (s.use == TitleListRecord::Use::CopyDest && !copy_queue && st == D3D12_RESOURCE_STATE_COMMON) {
                    st = D3D12_RESOURCE_STATE_COPY_DEST;
                }
            });
        }
        if (copy_queue) {
            for (const TitleListRecord::State& s : states) {
                apply(s, [](D3D12_RESOURCE_STATES& st) { st = D3D12_RESOURCE_STATE_COMMON; });
            }
        }
        // A readback copy of a texture these lists write or re-state runs first (a GPU wait for that copy only; it
        // waits for nothing itself). Then the readback of these textures waits for this queue's value
        // (TitleTexture::gpu_users), so that neither overlaps the other whichever comes first.
        if (coherency != nullptr && q->coherency_fence != nullptr) {
            std::uint64_t copied = 0;
            const std::uint64_t value = q->coherency_value + 1u;  // what the Signal below completes
            for (const auto& [t, sub] : users) {
                copied = std::max(copied, t->readback_value);
                std::erase_if(t->gpu_users, [&](const TitleTexture::GpuUser& e) {
                    ID3D12Fence* const f = e.domain < Impl::kCoherencyDomains
                                               ? im->coherency_fences[e.domain].load(std::memory_order_acquire)
                                               : nullptr;
                    return f != nullptr && f->GetCompletedValue() >= e.value;
                });
                const auto u = std::find_if(t->gpu_users.begin(), t->gpu_users.end(), [&](const TitleTexture::GpuUser& e) {
                    return e.domain == q->coherency_domain && e.subresource == sub;
                });
                if (u == t->gpu_users.end()) {
                    t->gpu_users.push_back(TitleTexture::GpuUser{sub, q->coherency_domain, value});
                } else {
                    u->value = std::max(u->value, value);
                }
            }
            if (copied != 0u && im->readback_fence != nullptr && im->readback_fence->GetCompletedValue() < copied &&
                FAILED(q->host->Wait(im->readback_fence.Get(), copied))) {
                readback_wait_failed = true;
            }
        }
        q->host->ExecuteCommandLists(static_cast<UINT>(host_lists.size()), host_lists.data());
        // The value the component was given (or one an earlier failed Signal owes it): it covers these lists too.
        if (q->coherency_fence != nullptr && (fence_value != 0u || q->coherency_owed)) {
            if (SUCCEEDED(q->host->Signal(q->coherency_fence, q->coherency_value + 1u))) {
                ++q->coherency_value;
                q->coherency_owed = false;
            } else {
                q->coherency_owed = true;  // its waiters find it at the queue's next submission
                signal_failed = true;
            }
        }
    } catch (...) {
        signal_failed = true;  // a lock could not be taken: nothing ran
    }
    if (readback_wait_failed) {
        note("d3d12_xs command queue ExecuteCommandLists: the queue could not wait for the readback copy of a texture "
             "in the title's own memory its lists change");
    }
    if (signal_failed) {
        note("d3d12_xs command queue ExecuteCommandLists: the queue's completion fence could not be signalled: the GPU "
             "writes to textures in the title's own memory complete for the CPU at the queue's next submission");
    }
}

void WINAPI queue_execute(void* self, UINT count, void* const* lists) noexcept {
    submit(self, count, lists);
}

// queue.rs `execute_x` (slot 0x108): the submission tagged with its frame `(count, lists, token,
// flags)`; there is no frame pipeline yet, so it runs as a plain one.
void WINAPI queue_execute_x(void* self, UINT count, void* const* lists, UINT64 /*token*/, UINT /*flags*/) noexcept {
    submit(self, count, lists);
}

// queue.rs `marker`: SetMarker / BeginEvent / EndEvent only matter to profilers.
void WINAPI queue_marker(void* /*self*/) noexcept {}

// queue.rs `nothing`: graphics TLB invalidation and kickoff; the host queue needs neither.
void WINAPI queue_nothing(void* /*self*/) noexcept {}

// The console fence the guest names, if it is one of the guest's live fences. Caller holds mu.
FenceObject* live_fence_locked(Impl* im, void* fence) noexcept {
    return fence != nullptr && holds(im->fences, fence) ? static_cast<FenceObject*>(fence) : nullptr;
}

// What tells a GPU write stalled behind a queue wait for a CPU signal (Impl::queue_waits; domain_wait in
// console_resources.cpp): a queue's signal of `fence` up to `value`, and a queue's wait for it.
void note_gpu_signal(Impl* im, ID3D12Fence* fence, std::uint64_t value) {
    std::lock_guard wl{im->wait_mu};
    for (auto& [f, v] : im->gpu_signalled) {
        if (f == fence) {
            v = std::max(v, value);
            return;
        }
    }
    im->gpu_signalled.emplace_back(fence, value);
}

void note_queue_wait(Impl* im, QueueObject* q, ID3D12Fence* fence, std::uint64_t value) noexcept {
    if (q->coherency_domain == 0u) {
        return;
    }
    try {
        std::uint64_t position = 0;
        {
            std::lock_guard sl{im->title_state_mu};
            position = q->coherency_value;
        }
        std::lock_guard wl{im->wait_mu};
        // Waits whose fence got there no longer hold anything up.
        std::erase_if(im->queue_waits, [](const Impl::QueueWaitRecord& w) {
            return w.fence->GetCompletedValue() >= w.value;
        });
        im->queue_waits.push_back(Impl::QueueWaitRecord{q->coherency_domain, position, ComPtr<ID3D12Fence>{fence}, value});
    } catch (...) {
    }
}

// queue.rs `signal`: a host queue signal of the fence's host fence; the console fence moves when the
// host GPU gets there (completion_loop).
HRESULT WINAPI queue_signal(void* self, void* fence_object, UINT64 value) noexcept {
    if (fence_object == nullptr) {
        return E_INVALIDARG;
    }
    Impl* const im = active();
    if (im == nullptr) {
        return E_UNEXPECTED;
    }
    {
        std::lock_guard lk{im->mu};
        FenceObject* const f = live_fence_locked(im, fence_object);
        if (f == nullptr || f->host == nullptr) {
            return E_INVALIDARG;
        }
        if (const HRESULT hr = ensure_completer_locked(im); FAILED(hr)) {
            return hr;
        }
        if (const HRESULT hr = queue(self)->host->Signal(f->host, value); FAILED(hr)) {
            return hr;
        }
        try {
            im->pending.push_back(PendingSignal{ComPtr<ID3D12Fence>{f->host}, f, value});
            note_gpu_signal(im, f->host, value);
        } catch (...) {
            return E_OUTOFMEMORY;
        }
    }
    (void)SetEvent(im->wake);
    return S_OK;
}

// queue.rs `signal_x` (slot 0xb8): with cache-flush flags; the host's work is coherent when it has run.
HRESULT WINAPI queue_signal_x(void* self, void* fence_object, UINT64 value, UINT /*flush*/) noexcept {
    return queue_signal(self, fence_object, value);
}

// queue.rs `signal2_x` (slot 0x100): with sync settings for the top and bottom of the pipe; the host
// signal comes after everything the queue was given.
HRESULT WINAPI queue_signal2_x(void* self, void* fence_object, UINT64 value, const void* /*bottom*/,
                               const void* /*top*/) noexcept {
    return queue_signal(self, fence_object, value);
}

// queue.rs `wait`: the host queue runs nothing it is given later until the fence's host fence reaches
// `value` (ReVIctory holds the submissions itself; here the host queue waits on the GPU).
HRESULT WINAPI queue_wait(void* self, void* fence_object, UINT64 value) noexcept {
    if (fence_object == nullptr) {
        return E_INVALIDARG;
    }
    Impl* const im = active();
    if (im == nullptr) {
        return E_UNEXPECTED;
    }
    std::lock_guard lk{im->mu};
    FenceObject* const f = live_fence_locked(im, fence_object);
    if (f == nullptr || f->host == nullptr) {
        return E_INVALIDARG;
    }
    QueueObject* const q = queue(self);
    if (const HRESULT hr = q->host->Wait(f->host, value); FAILED(hr)) {
        return hr;
    }
    note_queue_wait(im, q, f->host, value);
    return S_OK;
}

// queue.rs `timestamp_frequency`: the host queue's (ReVIctory reports a fixed 100 MHz CPU-timed clock,
// as its GPU timestamps are written on the CPU; here GPU timestamps would be the host GPU's).
HRESULT WINAPI queue_timestamp_frequency(void* self, UINT64* out) noexcept {
    if (out == nullptr) {
        return E_INVALIDARG;
    }
    return queue(self)->host->GetTimestampFrequency(out);
}

// queue.rs `clock_calibration`: the host GPU's and the CPU's clocks read together.
HRESULT WINAPI queue_clock_calibration(void* self, UINT64* gpu, UINT64* cpu) noexcept {
    if (gpu == nullptr || cpu == nullptr) {
        return E_INVALIDARG;
    }
    return queue(self)->host->GetClockCalibration(gpu, cpu);
}

// queue.rs `desc`: the description the queue was created with (a console one converted).
void WINAPI queue_desc(void* self, QueueDesc* out) noexcept {
    if (out != nullptr) {
        *out = queue(self)->desc;
    }
}

// The writes of a draw or dispatch to textures in the title's own memory (title_draw), then the indirect
// execution itself (console_indirect.cpp).
void WINAPI list_execute_indirect_titles(void* self, void* sig, UINT max, void* arguments, UINT64 offset, void* count,
                                         UINT64 count_offset) noexcept {
    ListObject* const l = list(self);
    if (!l->closed) {
        title_draw(l);
    }
    list_execute_indirect(self, sig, max, arguments, offset, count, count_offset);
}

// queue.rs `newer_slot`: the newer queue layout has two more methods before Signal, which moved from
// 0x70 to 0x80; every slot from 0x70 on is two later, the ones before it stay.
constexpr std::size_t newer_queue_slot(std::size_t older) noexcept {
    return older >= 14u ? older + 2u : older;
}

// queue.rs `METHODS` / `queue_table`: IUnknown 3, object 4, device child 1, queue 28 (12 as on PC, then
// console ones) in the older layout; 44 slots so that a method past them is recorded. The newer layout
// (`newer`) is the same methods at their newer slots (queue.rs NEWER_FUNCTIONS); offsets below are the
// older layout's. SuspendX / ResumeX (0xa8 / 0xb0) and PresentX (0xf0) are in console_frame.cpp. Left
// out: the page-mapping batch (0xe8, resources) and WaitX (0x118, newer 0x128; stated from a console SDK
// header).
std::array<Slot, kQueueSlots> queue_table(bool newer) noexcept {
    auto f = d3d12_object_table<kQueue>(std::make_index_sequence<kQueueSlots>{});
    const auto put = [&](std::size_t older, Slot fn) { f[newer ? newer_queue_slot(older) : older] = fn; };
    put(0, slot(&queue_query_interface));
    put(2, slot(&queue_release));
    put(7, slot(&child_get_device));             // 0x38 GetDevice
    put(10, slot(&queue_execute));               // 0x50 ExecuteCommandLists
    put(11, slot(&queue_marker));                // 0x58 SetMarker
    put(12, slot(&queue_marker));                // 0x60 BeginEvent
    put(13, slot(&queue_marker));                // 0x68 EndEvent
    put(14, slot(&queue_signal));                // 0x70 Signal
    put(15, slot(&queue_wait));                  // 0x78 Wait
    put(16, slot(&queue_timestamp_frequency));   // 0x80 GetTimestampFrequency
    put(17, slot(&queue_clock_calibration));     // 0x88 GetClockCalibration
    put(21, slot(&queue_suspend_x));             // 0xa8 SuspendX (console_frame.cpp)
    put(22, slot(&queue_resume_x));              // 0xb0 ResumeX
    put(30, slot(&queue_present_x));             // 0xf0 PresentX
    put(23, slot(&queue_signal_x));              // 0xb8
    put(24, slot(&queue_nothing));               // 0xc0 graphics TLB invalidation
    put(25, slot(&queue_nothing));               // 0xc8 kickoff
    put(26, slot(&queue_desc));                  // 0xd0 GetDesc
    put(32, slot(&queue_signal2_x));             // 0x100
    put(33, slot(&queue_execute_x));             // 0x108
    if (newer) {
        // queue.rs `queue_table`: the two methods the newer layout adds before Signal, InsertGpuMarker and
        // InsertTimingMarker, are profiler markers like SetMarker.
        f[14] = slot(&queue_marker);  // 0x70
        f[15] = slot(&queue_marker);  // 0x78
    }
    return f;
}

const std::array<Slot, kQueueSlots> kQueueTable = queue_table(false);
const std::array<Slot, kQueueSlots> kNewerQueueTable = queue_table(true);

// queue.rs `create`: a console queue over a host queue of the same type and priority.
HRESULT create_queue(const QueueDesc& desc, const GUID* iid, void** out, const char* method) noexcept {
    if (!is_one_of(iid, kQueueIids)) {
        return answer(kQueue, iid, nullptr, out);
    }
    if (out == nullptr) {
        return S_FALSE;  // asked only whether creation would succeed
    }
    *out = nullptr;
    Impl* const im = active();
    if (im == nullptr || im->host == nullptr) {
        return E_UNEXPECTED;
    }
    constexpr std::uint32_t kHostQueueFlags = D3D12_COMMAND_QUEUE_FLAG_DISABLE_GPU_TIMEOUT;
    if ((desc.flags & ~kHostQueueFlags) != 0u) {
        try {
            note(std::string{"d3d12_xs device "} + method + ": queue flags " + hex32(desc.flags & ~kHostQueueFlags) +
                 " are not implemented (the queue is created without them)");
        } catch (...) {
        }
    }
    D3D12_COMMAND_QUEUE_DESC hd{};
    hd.Type = static_cast<D3D12_COMMAND_LIST_TYPE>(desc.kind);
    hd.Priority = desc.priority;
    hd.Flags = static_cast<D3D12_COMMAND_QUEUE_FLAGS>(desc.flags & kHostQueueFlags);
    hd.NodeMask = 0u;
    ComPtr<ID3D12CommandQueue> host;
    if (const HRESULT hr = im->host->CreateCommandQueue(&hd, IID_PPV_ARGS(&host)); FAILED(hr)) {
        return hr;
    }
    auto* q = new (std::nothrow) QueueObject{};
    if (q == nullptr) {
        return E_OUTOFMEMORY;
    }
    // queue.rs `create`: a device created as ID3D12Device11 hands out queues of the newer layout.
    q->object.functions = im->newer_layouts ? kNewerQueueTable.data() : kQueueTable.data();
    q->kind = desc.kind;
    q->desc = desc;
    // The queue as a completion domain of the title-texture coherency: a fence it signals after submissions that
    // write textures in the title's memory (submit). A domain a released queue gave back first (its fence's values
    // go on), else a new one; none when every domain is in use (Impl::kCoherencyDomains).
    if (im->coherency != nullptr) {
        try {
            std::lock_guard lk{im->mu};
            if (!im->free_domains.empty()) {
                const Impl::FreeDomain f = im->free_domains.back();
                im->free_domains.pop_back();
                q->coherency_domain = f.domain;
                q->coherency_fence = f.fence;
                q->coherency_value = f.value;
                q->coherency_owed = f.owed;
            }
        } catch (...) {
        }
    }
    if (ComPtr<ID3D12Fence> fence; im->coherency != nullptr && q->coherency_fence == nullptr &&
                                   SUCCEEDED(im->host->CreateFence(0u, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        q->coherency_domain = add_coherency_domain(im, fence.Get());
        q->coherency_fence = q->coherency_domain != 0u ? fence.Get() : nullptr;
    }
    if (im->coherency != nullptr && q->coherency_fence == nullptr) {
        note(std::string{"d3d12_xs device "} + method +
             ": a queue made while every completion domain of the title-texture coherency is in use has none: its "
             "submissions that write or re-state a texture in the title's own memory are not run");
    }
    q->host = host.Detach();
    try {
        std::lock_guard lk{im->mu};
        im->queues.push_back(q);
        ++im->stats.queues_created;
    } catch (...) {
        q->host->Release();
        delete q;
        return E_OUTOFMEMORY;
    }
    return answer(kQueue, iid, q, out);
}

// ---- the command allocator (list.rs) -------------------------------------------------------------

HRESULT WINAPI allocator_query_interface(void* self, const GUID* iid, void** out) noexcept {
    return answer(kAllocator, iid, is_one_of(iid, kAllocatorIids) ? self : nullptr, out);
}

ULONG WINAPI allocator_release(void* self) noexcept {
    const auto [left, last] = drop_ref(self);
    if (!last) {
        return left;
    }
    Impl* const im = active();
    if (im == nullptr) {
        return 0u;
    }
    AllocatorObject* const a = allocator(self);
    {
        std::lock_guard lk{im->mu};
        const auto it = std::find(im->allocators.begin(), im->allocators.end(), a);
        if (it == im->allocators.end()) {
            return 0u;
        }
        im->allocators.erase(it);
        erase_private_data_locked(im, self);
        for (ListObject* l : im->lists) {
            if (l->allocator == a) {
                l->allocator = nullptr;
            }
        }
        let_go_held_locked(a);
    }
    if (a->host != nullptr) {
        a->host->Release();
    }
    delete a;
    return 0u;
}

// list.rs `allocator_reset`: ReVIctory records nothing into allocators; here the host allocator's
// memory is reused (the host fails it while a list of it is recording or on the GPU), and the host
// resources its commands held are let go: the title resets an allocator once its work has run.
HRESULT WINAPI allocator_reset(void* self) noexcept {
    AllocatorObject* const a = allocator(self);
    const HRESULT hr = a->host->Reset();
    if (SUCCEEDED(hr)) {
        if (Impl* const im = active(); im != nullptr) {
            std::lock_guard lk{im->mu};
            let_go_held_locked(a);
        }
    }
    return hr;
}

// list.rs ALLOCATOR_FUNCTIONS: IUnknown 3, object 4, device child 1, allocator 2. Left out: 0x48, the
// allocation callback (ReVIctory ignores it).
const std::array<Slot, kAllocatorSlots> kAllocatorTable = [] {
    auto f = d3d12_object_table<kAllocator>(std::make_index_sequence<kAllocatorSlots>{});
    f[0] = slot(&allocator_query_interface);
    f[2] = slot(&allocator_release);
    f[7] = slot(&child_get_device);  // 0x38 GetDevice
    f[8] = slot(&allocator_reset);   // 0x40 Reset
    return f;
}();

// ---- the command list (list.rs) --------------------------------------------------------------------

HRESULT WINAPI list_query_interface(void* self, const GUID* iid, void** out) noexcept {
    return answer(kList, iid, is_one_of(iid, kListIids) ? self : nullptr, out);
}

ULONG WINAPI list_release(void* self) noexcept {
    const auto [left, last] = drop_ref(self);
    if (!last) {
        return left;
    }
    Impl* const im = active();
    if (im == nullptr) {
        return 0u;
    }
    ListObject* const l = list(self);
    {
        std::lock_guard lk{im->mu};
        const auto it = std::find(im->lists.begin(), im->lists.end(), l);
        if (it == im->lists.end()) {
            return 0u;
        }
        im->lists.erase(it);
        erase_private_data_locked(im, self);
    }
    if (l->host1 != nullptr) {
        l->host1->Release();
    }
    if (l->host != nullptr) {
        l->host->Release();
    }
    delete l;
    return 0u;
}

UINT WINAPI list_type(void* self) noexcept {
    return list(self)->kind;
}

HRESULT WINAPI list_close(void* self) noexcept {
    ListObject* const l = list(self);
    const HRESULT hr = l->host->Close();
    if (SUCCEEDED(hr)) {
        l->closed = true;
    }
    return hr;
}

// The guest's live allocator named by `a` and the host pipeline of the initial pipeline state
// `pipeline` (null for none; a referenced host pipeline the caller releases), or an error. An object
// that is not a live pipeline of the device is recorded and refused.
HRESULT host_allocator_for(void* a, void* pipeline, const char* method, ID3D12CommandAllocator** out,
                           ID3D12PipelineState** initial) noexcept {
    *out = nullptr;
    *initial = nullptr;
    if (a == nullptr) {
        return E_INVALIDARG;
    }
    Impl* const im = active();
    if (im == nullptr) {
        return E_UNEXPECTED;
    }
    Later later;
    std::lock_guard lk{im->mu};
    if (!holds(im->allocators, a)) {
        return E_INVALIDARG;
    }
    if (pipeline != nullptr) {
        PipelineObject* const p = live_pipeline_locked(im, pipeline);
        if (p == nullptr) {
            try {
                later.line = std::string{"d3d12_xs "} + method + ": an initial pipeline state that is not a live pipeline";
            } catch (...) {
            }
            return E_INVALIDARG;
        }
        p->host->AddRef();
        *initial = p->host;
    }
    *out = allocator(a)->host;
    return S_OK;
}

// The commands of `l` hold the initial pipeline `initial` (consumes the reference). Caller holds mu.
void hold_initial_locked(ListObject* l, ID3D12PipelineState* initial) {
    if (initial == nullptr) {
        return;
    }
    if (l->allocator != nullptr) {
        try {
            l->allocator->held.push_back(initial);
            return;
        } catch (...) {
        }
    }
    initial->Release();
}

// list.rs `reset`: the host list records again into the allocator's memory, with the initial pipeline
// state's host pipeline.
HRESULT WINAPI list_reset(void* self, void* a, void* pipeline) noexcept {
    ID3D12CommandAllocator* host_allocator = nullptr;
    ID3D12PipelineState* initial = nullptr;
    if (const HRESULT hr = host_allocator_for(a, pipeline, "command list Reset", &host_allocator, &initial); FAILED(hr)) {
        return hr;
    }
    ListObject* const l = list(self);
    const HRESULT hr = l->host->Reset(host_allocator, initial);
    Impl* const im = active();
    if (SUCCEEDED(hr) && im != nullptr) {
        l->closed = false;
        l->title.clear();
        std::lock_guard lk{im->mu};
        l->allocator = holds(im->allocators, a) ? allocator(a) : nullptr;
        hold_initial_locked(l, initial);
    } else if (initial != nullptr) {
        initial->Release();
    }
    return hr;
}

// list.rs `reset_x` (slot 0x448): the flags only tune the console's command memory.
HRESULT WINAPI list_reset_x(void* self, void* a, void* pipeline, UINT /*flags*/) noexcept {
    return list_reset(self, a, pipeline);
}

}  // namespace

bool recording(ListObject* l, const char* method) noexcept {
    if (!l->closed) {
        return true;
    }
    try {
        note(std::string{"d3d12_xs command list "} + method + ": called on a closed list (not recorded)");
    } catch (...) {
    }
    return false;
}

namespace {

// list.rs `state::topology`: the desktop's topologies go to the host list; the console's own (fan,
// rectangles, line loop, quads, quad strip - draw.rs) are recorded and not set: ReVIctory draws them
// as triangle lists, which this runtime does not do silently.
void WINAPI list_topology(void* self, UINT topology) noexcept {
    ListObject* const l = list(self);
    if (!recording(l, "IASetPrimitiveTopology")) {
        return;
    }
    const bool desktop = topology <= 5u || (topology >= 10u && topology <= 13u) || (topology >= 33u && topology <= 64u);
    if (!desktop) {
        try {
            note("d3d12_xs command list IASetPrimitiveTopology: console topology " + std::to_string(topology) +
                 " not implemented");
        } catch (...) {
        }
        return;
    }
    l->host->IASetPrimitiveTopology(static_cast<D3D12_PRIMITIVE_TOPOLOGY>(topology));
}

// list.rs `state::viewports` / `scissors` / `blend_factor` / `stencil_ref` / `depth_bounds`: the
// desktop layouts, set on the host list at once.
void WINAPI list_viewports(void* self, UINT count, const D3D12_VIEWPORT* viewports) noexcept {
    ListObject* const l = list(self);
    if (recording(l, "RSSetViewports")) {
        l->host->RSSetViewports(viewports != nullptr ? count : 0u, viewports);
    }
}

void WINAPI list_scissors(void* self, UINT count, const D3D12_RECT* rects) noexcept {
    ListObject* const l = list(self);
    if (recording(l, "RSSetScissorRects")) {
        l->host->RSSetScissorRects(rects != nullptr ? count : 0u, rects);
    }
}

void WINAPI list_blend_factor(void* self, const FLOAT* factor) noexcept {
    ListObject* const l = list(self);
    if (recording(l, "OMSetBlendFactor")) {
        l->host->OMSetBlendFactor(factor);
    }
}

void WINAPI list_stencil_ref(void* self, UINT reference) noexcept {
    ListObject* const l = list(self);
    if (recording(l, "OMSetStencilRef")) {
        l->host->OMSetStencilRef(reference);
    }
}

void WINAPI list_depth_bounds(void* self, FLOAT min, FLOAT max) noexcept {
    ListObject* const l = list(self);
    if (!recording(l, "OMSetDepthBounds")) {
        return;
    }
    if (l->host1 == nullptr) {
        note("d3d12_xs command list OMSetDepthBounds: the host list has no depth bounds (not recorded)");
        return;
    }
    l->host1->OMSetDepthBounds(min, max);
}

// The newer list's 0x4a0 (list.rs `allocate_upload`: `(size, alignment) -> pointer`, memory the list owns
// until it is reset, at the same address for CPU and GPU), stated from a console SDK header and not served:
// recorded like any unserved slot, and null - what the method returns on failure - rather than E_NOTIMPL,
// which a caller would take for a pointer.
void* WINAPI list_allocate_upload_unserved(void* /*self*/, UINT /*size*/, UINT /*alignment*/) noexcept {
    note_missing(kList, 148u);
    return nullptr;
}

// list.rs `newer_slot`: the newer list layout has two more methods after the clears (0x198 / 0x1a0)
// and before ExecuteIndirect, which moved from 0x1d8 to 0x1e8; every slot from 0x1d8 on is two later.
constexpr std::size_t newer_list_slot(std::size_t older) noexcept {
    return older >= 59u ? older + 2u : older;
}

// list.rs `METHODS` / `MORE_METHODS`, the older layout: IUnknown 3, object 4, device child 1, list 1,
// graphics list 96 (59 as on PC, then console ones), then versions 1-6: 140 slots, 160 in the table.
// Served: copies, barriers, descriptor heaps, vertex / index buffers, targets and clears
// (console_recording.cpp); draws, dispatch, pipeline state, root signatures and root arguments
// (console_draw.cpp; ReVIctory ignores the root signature slots, as its translated shaders carry their
// own - here they bind the host root signature); queries and resolves (console_query.cpp); indirect
// execution (console_indirect.cpp). Left out: UAV clears, the console's memory copy, its copy variants (0x298 / 0x2a0), mesh dispatch and pipeline
// syncs; the bottom-of-pipe writes (0x228 / 0x230), waits for memory values (0x238 / 0x240) and upload
// allocation (stated from a console SDK header); ignored state (pixel shader depth order, shading rate
// - not answered with a success that does nothing).
//
// The newer layout (`newer`) is the same methods at their newer slots (list.rs `list_table`,
// NEWER_LIST_FUNCTIONS); offsets below are the older layout's.
std::array<Slot, kListSlots> list_table(bool newer) noexcept {
    auto f = d3d12_object_table<kList>(std::make_index_sequence<kListSlots>{});
    const auto put = [&](std::size_t older, Slot fn) { f[newer ? newer_list_slot(older) : older] = fn; };
    put(0, slot(&list_query_interface));
    put(2, slot(&list_release));
    put(7, slot(&child_get_device));    // 0x38 GetDevice
    put(8, slot(&list_type));           // 0x40 GetType
    put(9, slot(&list_close));          // 0x48 Close
    put(10, slot(&list_reset));         // 0x50 Reset
    put(12, slot(&list_draw));          // 0x60 DrawInstanced (console_draw.cpp)
    put(13, slot(&list_draw_indexed));  // 0x68 DrawIndexedInstanced
    put(14, slot(&list_dispatch));      // 0x70 Dispatch
    put(25, slot(&list_set_pipeline));  // 0xc8 SetPipelineState
    put(33, slot(&list_compute_root_signature));   // 0x108 SetComputeRootSignature
    put(34, slot(&list_graphics_root_signature));  // 0x110 SetGraphicsRootSignature
    put(35, slot(&list_compute_table));            // 0x118 SetComputeRootDescriptorTable
    put(36, slot(&list_graphics_table));           // 0x120 SetGraphicsRootDescriptorTable
    put(37, slot(&list_compute_constant));         // 0x128 SetComputeRoot32BitConstant
    put(38, slot(&list_graphics_constant));        // 0x130 SetGraphicsRoot32BitConstant
    put(39, slot(&list_compute_constants));        // 0x138 SetComputeRoot32BitConstants
    put(40, slot(&list_graphics_constants));       // 0x140 SetGraphicsRoot32BitConstants
    put(41, slot(&list_compute_cbv));              // 0x148 SetComputeRootConstantBufferView
    put(42, slot(&list_graphics_cbv));             // 0x150 SetGraphicsRootConstantBufferView
    put(43, slot(&list_compute_srv));              // 0x158 SetComputeRootShaderResourceView
    put(44, slot(&list_graphics_srv));             // 0x160 SetGraphicsRootShaderResourceView
    put(45, slot(&list_compute_uav));              // 0x168 SetComputeRootUnorderedAccessView
    put(46, slot(&list_graphics_uav));             // 0x170 SetGraphicsRootUnorderedAccessView
    put(15, slot(&list_copy_buffer_region));   // 0x78 CopyBufferRegion
    put(16, slot(&list_copy_texture_region));  // 0x80 CopyTextureRegion
    put(17, slot(&list_copy_resource));        // 0x88 CopyResource
    put(26, slot(&list_barrier));              // 0xd0 ResourceBarrier
    put(28, slot(&list_begin_query));          // 0xe0 BeginQuery (console_query.cpp)
    put(29, slot(&list_end_query));            // 0xe8 EndQuery
    put(30, slot(&list_resolve_query));        // 0xf0 ResolveQueryData
    put(32, slot(&list_descriptor_heaps));     // 0x100 SetDescriptorHeaps
    put(47, slot(&list_index_buffer));         // 0x178 IASetIndexBuffer
    put(48, slot(&list_vertex_buffers));       // 0x180 IASetVertexBuffers
    put(50, slot(&list_render_targets));       // 0x190 OMSetRenderTargets
    put(51, slot(&list_clear_dsv));            // 0x198 ClearDepthStencilView
    put(52, slot(&list_clear_rtv));            // 0x1a0 ClearRenderTargetView
    put(59, slot(&list_execute_indirect_titles));  // 0x1d8 ExecuteIndirect (console_indirect.cpp; newer 0x1e8)
    put(20, slot(&list_topology));      // 0xa0 IASetPrimitiveTopology
    put(21, slot(&list_viewports));     // 0xa8 RSSetViewports
    put(22, slot(&list_scissors));      // 0xb0 RSSetScissorRects
    put(23, slot(&list_blend_factor));  // 0xb8 OMSetBlendFactor
    put(24, slot(&list_stencil_ref));   // 0xc0 OMSetStencilRef
    put(68, slot(&list_depth_bounds));  // 0x220 OMSetDepthBounds (newer 0x230)
    put(137, slot(&list_reset_x));      // 0x448 ResetX (newer 0x458)
    if (newer) {
        // list.rs NEWER_METHODS: 0x470 OMSetSampleMaskX, 0x490 the enhanced barrier groups and 0x4a0 upload
        // allocation are not served. The sample mask and the barrier groups stay recorded gaps that do
        // nothing (their callers take no result); upload allocation returns null, its failure value.
        f[148] = slot(&list_allocate_upload_unserved);  // 0x4a0
    }
    return f;
}

const std::array<Slot, kListSlots> kListTable = list_table(false);
const std::array<Slot, kListSlots> kNewerListTable = list_table(true);

// list.rs `new_list`: lists start open, as in D3D12, recording into the allocator's host allocator.
HRESULT create_list(UINT kind, void* a, void* pipeline, const GUID* iid, void** out, const char* method) noexcept {
    if (a == nullptr) {
        return E_INVALIDARG;
    }
    if (!is_one_of(iid, kListIids)) {
        return answer(kList, iid, nullptr, out);
    }
    if (out == nullptr) {
        return S_FALSE;  // asked only whether creation would succeed
    }
    *out = nullptr;
    Impl* const im = active();
    if (im == nullptr || im->host == nullptr) {
        return E_UNEXPECTED;
    }
    ID3D12CommandAllocator* host_allocator = nullptr;
    ID3D12PipelineState* initial_ref = nullptr;
    if (const HRESULT hr = host_allocator_for(a, pipeline, method, &host_allocator, &initial_ref); FAILED(hr)) {
        return hr;
    }
    ComPtr<ID3D12PipelineState> initial;
    initial.Attach(initial_ref);
    ComPtr<ID3D12GraphicsCommandList> host;
    if (const HRESULT hr = im->host->CreateCommandList(0u, static_cast<D3D12_COMMAND_LIST_TYPE>(kind), host_allocator,
                                                       initial.Get(), IID_PPV_ARGS(&host));
        FAILED(hr)) {
        return hr;
    }
    ComPtr<ID3D12GraphicsCommandList1> host1;
    (void)host.As(&host1);
    auto* l = new (std::nothrow) ListObject{};
    if (l == nullptr) {
        return E_OUTOFMEMORY;
    }
    // list.rs `boxed`: a device created as ID3D12Device11 hands out lists of the newer layout.
    l->object.functions = im->newer_layouts ? kNewerListTable.data() : kListTable.data();
    l->kind = kind;
    l->host = host.Detach();
    l->host1 = host1.Detach();
    l->closed = false;
    try {
        std::lock_guard lk{im->mu};
        l->allocator = holds(im->allocators, a) ? allocator(a) : nullptr;
        im->lists.push_back(l);
        ++im->stats.lists_created;
        hold_initial_locked(l, initial.Detach());
    } catch (...) {
        if (l->host1 != nullptr) {
            l->host1->Release();
        }
        l->host->Release();
        delete l;
        return E_OUTOFMEMORY;
    }
    return answer(kList, iid, l, out);
}

}  // namespace

// ---- device slots (device.rs FUNCTIONS) ------------------------------------------------------------

// 0x40 CreateCommandQueue(desc, iid, out) - queue.rs `create`.
HRESULT WINAPI device_create_queue(void* /*self*/, const void* desc, const GUID* iid, void** out) noexcept {
    if (desc == nullptr) {
        return E_INVALIDARG;
    }
    QueueDesc d{};
    std::memcpy(&d, desc, sizeof(d));
    return create_queue(d, iid, out, "CreateCommandQueue");
}

// 0x180 CreateCommandQueueX(desc, iid, out) - queue.rs `create_x`: the host picks engines itself, so
// the queue is created as on PC (priority normal, one node).
HRESULT WINAPI device_create_queue_x(void* /*self*/, const void* desc, const GUID* iid, void** out) noexcept {
    if (desc == nullptr) {
        return E_INVALIDARG;
    }
    QueueDescX x{};
    std::memcpy(&x, desc, sizeof(x));
    const QueueDesc d{x.kind, 0, x.flags, 1u};
    return create_queue(d, iid, out, "CreateCommandQueueX");
}

// 0x48 CreateCommandAllocator(type, iid, out) - list.rs `create_allocator`.
HRESULT WINAPI device_create_allocator(void* /*self*/, UINT kind, const GUID* iid, void** out) noexcept {
    if (!is_one_of(iid, kAllocatorIids)) {
        return answer(kAllocator, iid, nullptr, out);
    }
    if (out == nullptr) {
        return S_FALSE;
    }
    *out = nullptr;
    Impl* const im = active();
    if (im == nullptr || im->host == nullptr) {
        return E_UNEXPECTED;
    }
    ComPtr<ID3D12CommandAllocator> host;
    if (const HRESULT hr = im->host->CreateCommandAllocator(static_cast<D3D12_COMMAND_LIST_TYPE>(kind), IID_PPV_ARGS(&host));
        FAILED(hr)) {
        return hr;
    }
    auto* a = new (std::nothrow) AllocatorObject{};
    if (a == nullptr) {
        return E_OUTOFMEMORY;
    }
    a->object.functions = kAllocatorTable.data();
    a->kind = kind;
    a->host = host.Detach();
    try {
        std::lock_guard lk{im->mu};
        im->allocators.push_back(a);
        ++im->stats.allocators_created;
    } catch (...) {
        a->host->Release();
        delete a;
        return E_OUTOFMEMORY;
    }
    return answer(kAllocator, iid, a, out);
}

// 0x60 CreateCommandList(nodes, type, allocator, pipeline, iid, out) - list.rs `create_list`.
HRESULT WINAPI device_create_list(void* /*self*/, UINT /*nodes*/, UINT kind, void* a, void* pipeline, const GUID* iid,
                                  void** out) noexcept {
    return create_list(kind, a, pipeline, iid, out, "CreateCommandList");
}

// 0x248 CreateCommandListX(desc, allocator, pipeline, iid, out) - list.rs `create_list_x`.
HRESULT WINAPI device_create_list_x(void* /*self*/, const void* desc, void* a, void* pipeline, const GUID* iid,
                                    void** out) noexcept {
    if (desc == nullptr) {
        return E_INVALIDARG;
    }
    ListDesc d{};
    std::memcpy(&d, desc, sizeof(d));
    return create_list(d.kind, a, pipeline, iid, out, "CreateCommandListX");
}

}  // namespace detail

// ---- end of the guest process ------------------------------------------------------------------------

ConsoleGraphics::Impl::~Impl() {
    shut_down();
}

void ConsoleGraphics::Impl::shut_down() noexcept {
    using namespace detail;
    if (shut.exchange(true)) {
        return;
    }
    // What the queues were given finishes before anything goes (bounded).
    try {
        std::vector<ID3D12CommandQueue*> hosts;
        for (QueueObject* q : queues) {
            hosts.push_back(q->host);
        }
        if (!drain_host_queues(host.Get(), hosts, kDrainTimeoutMs)) {
            diagnose("d3d12_xs: the host queues did not finish their work within 5 s at guest process exit");
        }
    } catch (...) {
    }
    release_title_coherency(this);
    if (completer.joinable()) {
        {
            std::lock_guard lk{mu};
            stopping = true;
        }
        (void)SetEvent(wake);
        completer.join();
    }
    // A host wait for a signal never reached may still set `fired`: then it stays open.
    const bool unreached = !pending.empty();
    pending.clear();
    if (wake != nullptr) {
        CloseHandle(wake);
    }
    if (fired != nullptr && !unreached) {
        CloseHandle(fired);
    }
    wake = nullptr;
    fired = nullptr;
    // The output's work finishes, the present hook lets go of what it made on the device, then the
    // swap chain and the window go - before any object of the guest (console_frame.cpp).
    frame_shut_down_output(this);
    for (ListObject* l : lists) {
        if (l->host1 != nullptr) {
            l->host1->Release();
        }
        l->host->Release();
        delete l;
    }
    lists.clear();
    for (AllocatorObject* a : allocators) {
        let_go_held_locked(a);
        a->host->Release();
        delete a;
    }
    allocators.clear();
    free_pipeline_objects(this);
    free_query_heaps(this);
    free_command_signatures(this);
    free_resource_objects(this);
    for (QueueObject* q : queues) {
        q->host->Release();
        delete q;
    }
    queues.clear();
    for (FenceObject* f : fences) {
        if (f->host != nullptr) {
            f->host->Release();
        }
        delete f;
    }
    fences.clear();
    device.reset();
    host1.Reset();
    // The last debug-layer messages and whether the device was removed; then the host device's last
    // reference of this runtime, and how many others are left (none, when nothing else holds it).
    frame_before_host_release(this);
    if (host != nullptr) {
        frame_host_device_released(this, host.Reset());
    }
}

}  // namespace pz::abi::console_gpu
