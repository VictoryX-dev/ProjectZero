// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-064: the task-queue area: XTaskQueue and XAsync as the runtime's task-queue provider object.
// Adapted to C++ from ReVIctory (GPL-3.0-or-later, commit 22c60db,
// crates/victory-hle/src/modules/xasync.rs; the table at the end of that file is the model of the
// slot layout). The model: a queue has a work port and a completion port, each dispatched manually
// (the title's thread calls dispatch), on a thread pool, serialised on one thread, or immediately on
// the submitting thread. A queue handle is the address of the queue (duplicating and closing a
// handle count references); a null handle is the process queue; a port handle is the address of the
// port. An async block's system area holds the call's status and result size.
//
// What is served here: manual ports (callbacks run on the thread that calls dispatch, in submission
// order, delayed ones when they come due), immediate ports (the callback runs on the submitting
// thread), thread-pool and serialized ports (callbacks run on provider threads, see below), the
// default process queue (a null handle until the title sets one: a thread-pool queue made on first
// use, as in the model), queue termination, monitors, and the async-block protocol (begin, schedule,
// run, complete, cancel, get status / result size / result) over them.
//
// Provider threads: GuestProcessServices::create_provider_thread makes guest threads that run this
// file's worker loop, so a worker may call guest callbacks. One shared set of workers serves every
// thread-pool and serialized port: it starts with one worker on the first submission to such a port
// and grows, up to kMaxWorkers, when more callbacks are ready than workers are idle (the model also
// starts a thread whenever tasks outnumber idle workers, so a callback that blocks on another does
// not starve it; the cap is this runtime's addition and a title with more than kMaxWorkers callbacks
// waiting on each other would starve). Thread-pool ports run callbacks in submission order as workers
// become free, concurrently. A serialized port runs one callback at a time in submission order (the
// model gives each such port a thread of its own; here the port is a one-at-a-time claim on the
// shared workers, which gives the same observable order). Delayed callbacks wait in their port until
// due; an idle worker promotes them (the model sleeps a thread per delayed callback). Monitors are
// told on the submitting thread, as the model does, and on the promoting worker for delayed ones.
// Terminating a queue cancels what is queued or delayed exactly as for a manual port (callbacks run
// with `canceled` on the terminating thread, then the termination callback); a callback already
// started is not interrupted and the call does not wait for it. Closing the last handle of a queue
// does not drop its queued callbacks on these ports: they still run, as in the model (a manual
// port's cannot be dispatched any more, so those are dropped).
//
// Exit: workers wait on the guest process's exit event alongside their own handles and return when
// it is signalled; a callback is never started after that. A worker holds no lock and owns nothing
// with a destructor across a call into guest code (it only holds plain data there); the host
// functions that wrap provider calls (work_task) keep a shared reference across the call, which the
// exit path may abandon as a small leak. Destroying the state waits (bounded) for the workers.
//
// What is not implemented: delayed callbacks on immediate ports (the submitter's thread cannot wait;
// recorded, E_NOTIMPL); a pool or serialized port when the process offers no provider threads
// (recorded, E_NOTIMPL). Wait handles (0xa0, 0xa8), the time-sensitivity calls (0xd8, 0xe0) and slots
// 0x40 and 0xf0 are not implemented (the model has none either).
//
// Locking: one mutex guards everything here and is never held while guest code runs (callbacks,
// monitors, providers) or while a provider thread is created. Waits on guest threads (dispatch with a
// timeout, GetStatus with wait) are condition-variable waits in short slices that end at their
// deadline, when the call completes, when the queue is terminated or when the guest process exits.

#include "console_service_internal.hpp"

#include "pz/abi/abi_provider.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <optional>
#include <set>

namespace pz::abi::console_services {

namespace tq {

using Clock = std::chrono::steady_clock;

using Callback = void(WINAPI*)(void* context, bool canceled);
using MonitorCallback = void(WINAPI*)(void* context, const void* queue, std::uint32_t port);
using TerminatedCallback = void(WINAPI*)(void* context);

struct AsyncBlock;
using CompletionRoutine = void(WINAPI*)(AsyncBlock* block);

// The system area words of an async block: [unused, status, result size, unused].
struct AsyncBlock {
    const void* queue;
    void* context;
    CompletionRoutine callback;
    std::uintptr_t internal[4];
};
static_assert(sizeof(AsyncBlock) == 0x38);

struct ProviderData {
    AsyncBlock* block;
    std::size_t buffer_size;
    void* buffer;
    void* context;
};
using Provider = HRESULT(WINAPI*)(std::uint32_t op, const ProviderData* data);
using WorkFn = HRESULT(WINAPI*)(AsyncBlock* block);

inline constexpr std::uint32_t kWork = 0;
inline constexpr std::uint32_t kCompletion = 1;
inline constexpr std::uint32_t kInfinite = 0xFFFFFFFFu;

// XAsyncProvider operations (xasync.rs OP_*).
inline constexpr std::uint32_t kOpBegin = 0;
inline constexpr std::uint32_t kOpDoWork = 1;
inline constexpr std::uint32_t kOpGetResult = 2;
inline constexpr std::uint32_t kOpCancel = 3;
inline constexpr std::uint32_t kOpCleanup = 4;

enum class Mode : std::uint32_t { Manual = 0, ThreadPool = 1, Serialized = 2, Immediate = 3 };

// A callback of the guest (or of this area) and its context.
struct Task {
    void* context{nullptr};
    Callback callback{nullptr};
    void run(bool canceled) const { callback(context, canceled); }
};

struct Queue;

struct Delayed {
    Clock::time_point due;
    std::uint64_t seq;
    std::uint32_t port;
    Task task;
    std::shared_ptr<Queue> owner;
};

struct Port {
    explicit Port(Mode m) : mode{m} {}
    Mode mode;
    std::deque<Task> tasks;
    std::vector<Delayed> delayed;
    bool busy{false};  // serialized: a callback of this port is running or its turn is queued
};

struct Monitor {
    std::uint64_t token;
    void* context;
    MonitorCallback callback;
};

// A monitor to be told by a worker, as plain data (a worker holds nothing else across the call).
struct Notice {
    Monitor monitor;
    const void* queue;
    std::uint32_t port;
};

struct Queue {
    std::shared_ptr<Port> ports[2];
    std::vector<Monitor> monitors;
    bool terminated{false};
    std::uint32_t handles{0};  // open handles (duplicates)
};

// One async call in flight, until its result is taken or it fails.
struct Call {
    Provider provider{nullptr};
    void* context{nullptr};
    const void* identity{nullptr};
    bool done{false};       // completion claimed (the first one wins)
    bool published{false};  // status and result size are in the block
};

// The work of XAsyncSchedule: belongs to the call that scheduled it.
struct WorkItem {
    std::shared_ptr<Call> call;
    AsyncBlock* block;
};

}  // namespace tq

struct TaskQueueState {
    std::mutex mu;
    std::condition_variable cv;
    bool closing{false};
    // Open queue handles, by handle value (the queue's address).
    std::map<const void*, std::shared_ptr<tq::Queue>> handles;
    // The process queue: 0 never set, 1 set to `process_queue`, 2 cleared by the title.
    int process_state{0};
    std::shared_ptr<tq::Queue> process_queue;
    std::uint64_t next_seq{0};
    std::uint64_t next_token{1};
    std::map<const tq::AsyncBlock*, std::shared_ptr<tq::Call>> calls;
    std::set<tq::WorkItem*> live_work;

    // Provider threads (thread-pool and serialized ports).
    GuestProcessServices* process{nullptr};
    HANDLE exit_event{nullptr};  // the guest process's exit-requested event (not owned; may be null)
    HANDLE sem{nullptr};         // one count per ready entry (and per nudge); made with the first worker
    HANDLE stop{nullptr};        // set when this state is destroyed
    std::atomic<std::uint32_t> workers_alive{0};
    std::atomic<std::uint32_t> idle{0};
    std::deque<std::shared_ptr<tq::Port>> ready;                 // ports with a callback to run
    std::vector<std::weak_ptr<tq::Port>> exec_ports;             // every thread-pool / serialized port
    std::deque<tq::Notice> notices;                              // monitors to tell on a worker
    std::map<tq::Port*, std::shared_ptr<tq::Port>> serial_running;  // keeps a running serialized port alive

    explicit TaskQueueState(GuestProcessServices* p) : process{p} {
        exit_event = p != nullptr ? static_cast<HANDLE>(p->exit_requested_event()) : nullptr;
    }

    ~TaskQueueState() {
        {
            std::lock_guard lk{mu};
            closing = true;
        }
        cv.notify_all();
        if (stop != nullptr) {
            (void)SetEvent(stop);
        }
        // The workers return at the exit event or this one; a worker the guest's exit path abandoned
        // inside a callback never counts down, so the wait is bounded.
        // (2 s by the clock: Sleep(1) lasts a timer tick, up to 15.6 ms.)
        const ULONGLONG deadline = GetTickCount64() + 2000u;
        while (workers_alive.load(std::memory_order_acquire) != 0u && GetTickCount64() < deadline) {
            Sleep(1u);
        }
        if (sem != nullptr) {
            (void)CloseHandle(sem);
        }
        if (stop != nullptr) {
            (void)CloseHandle(stop);
        }
        // Work still queued is dropped with the queues, never run.
        for (tq::WorkItem* w : live_work) {
            delete w;
        }
        live_work.clear();
    }
};

void TaskQueueStateDeleter::operator()(TaskQueueState* s) const noexcept {
    delete s;
}

namespace detail {

std::unique_ptr<TaskQueueState, TaskQueueStateDeleter> create_task_state(GuestProcessServices* process) {
    return std::unique_ptr<TaskQueueState, TaskQueueStateDeleter>{new TaskQueueState{process}};
}

}  // namespace detail

namespace {

using namespace tq;

constexpr const char* kGapDelayedImmediate = "task queue: delayed callback on an immediate port not implemented (needs a timer thread)";
constexpr const char* kGapNoThreads =
    "task queue: thread-pool and serialized dispatch need provider threads and this process offers none";

// The most workers the shared set grows to (see the file comment).
constexpr std::uint32_t kMaxWorkers = 16u;
// A guest-thread wait looks at the exit event at least this often.
constexpr std::chrono::milliseconds kWaitSlice{20};

TaskQueueState* state() noexcept {
    ConsoleServices::Impl* const im = detail::active();
    return im != nullptr ? im->tasks.get() : nullptr;
}

bool is_async(Mode m) noexcept {
    return m == Mode::ThreadPool || m == Mode::Serialized;
}

// True once guest exit or cancellation was requested.
bool exiting(const TaskQueueState& st) noexcept {
    return st.exit_event != nullptr && WaitForSingleObject(st.exit_event, 0u) == WAIT_OBJECT_0;
}

// A port of `m`; thread-pool and serialized ones are listed for the workers. Caller holds mu.
std::shared_ptr<Port> make_port_locked(TaskQueueState& st, Mode m) {
    auto p = std::make_shared<Port>(m);
    if (is_async(m)) {
        st.exec_ports.erase(std::remove_if(st.exec_ports.begin(), st.exec_ports.end(),
                                           [](const std::weak_ptr<Port>& w) { return w.expired(); }),
                            st.exec_ports.end());
        st.exec_ports.push_back(p);
    }
    return p;
}

enum class How { Found, Invalid };

struct Resolved {
    std::shared_ptr<Queue> q;
    How how{How::Invalid};
};

// The queue behind a handle; a null handle is the process queue, a thread-pool queue made on first
// use unless the title set one or cleared it (xasync.rs `process_queue`). Caller holds mu.
Resolved resolve_locked(TaskQueueState& st, const void* handle) {
    if (handle == nullptr) {
        if (st.process_state == 0) {
            auto q = std::make_shared<Queue>();
            q->ports[kWork] = make_port_locked(st, Mode::ThreadPool);
            q->ports[kCompletion] = make_port_locked(st, Mode::ThreadPool);
            st.process_queue = std::move(q);
            st.process_state = 1;
        }
        if (st.process_state == 1 && st.process_queue != nullptr) {
            return {st.process_queue, How::Found};
        }
        return {nullptr, How::Invalid};
    }
    const auto it = st.handles.find(handle);
    if (it == st.handles.end()) {
        return {nullptr, How::Invalid};
    }
    return {it->second, How::Found};
}

// A new handle to `q` (the queue's address). Caller holds mu.
const void* add_handle_locked(TaskQueueState& st, const std::shared_ptr<Queue>& q) {
    st.handles.try_emplace(q.get(), q);
    ++q->handles;
    return q.get();
}

std::shared_ptr<Port> find_port_locked(TaskQueueState& st, const void* handle) {
    const auto probe = [&](const std::shared_ptr<Queue>& q) -> std::shared_ptr<Port> {
        for (const auto& p : q->ports) {
            if (p.get() == handle) {
                return p;
            }
        }
        return nullptr;
    };
    for (const auto& [h, q] : st.handles) {
        if (auto p = probe(q)) {
            return p;
        }
    }
    return st.process_queue != nullptr ? probe(st.process_queue) : nullptr;
}

// Moves the delayed callbacks of `p` that are due into its queue of tasks, in due order, and notes
// which monitors to tell. Caller holds mu.
struct Fire {
    std::shared_ptr<Queue> queue;
    std::uint32_t port;
    std::vector<Monitor> monitors;
};
void promote_due_locked(Port& p, Clock::time_point now, std::vector<Fire>& fired) {
    if (p.delayed.empty()) {
        return;
    }
    std::vector<Delayed> due;
    for (auto it = p.delayed.begin(); it != p.delayed.end();) {
        if (it->due <= now) {
            due.push_back(std::move(*it));
            it = p.delayed.erase(it);
        } else {
            ++it;
        }
    }
    std::sort(due.begin(), due.end(), [](const Delayed& a, const Delayed& b) {
        return a.due != b.due ? a.due < b.due : a.seq < b.seq;
    });
    for (auto& d : due) {
        p.tasks.push_back(d.task);
        fired.push_back(Fire{d.owner, d.port, d.owner->monitors});
    }
}

void tell_monitors(const std::shared_ptr<Queue>& q, std::uint32_t port, const std::vector<Monitor>& monitors) {
    for (const Monitor& m : monitors) {
        m.callback(m.context, q.get(), port);
    }
}

// ---- provider threads (thread-pool and serialized ports) ---------------------------------------------

// Makes `p` ready to run a callback: a thread-pool port gets one entry per callback, a serialized port
// one entry while it is idle (its worker asks for the next turn when a callback has returned).
// Caller holds mu; the semaphore exists (a worker was started before the first callback was queued).
void queue_ready_locked(TaskQueueState& st, const std::shared_ptr<Port>& p) {
    if (p->mode == Mode::Serialized) {
        if (p->busy) {
            return;
        }
        p->busy = true;
    }
    st.ready.push_back(p);
    (void)ReleaseSemaphore(st.sem, 1, nullptr);
}

// The delayed callbacks of `p` that are due, removed from it. Caller holds mu.
std::vector<Delayed> extract_due_locked(Port& p, Clock::time_point now) {
    std::vector<Delayed> due;
    for (auto it = p.delayed.begin(); it != p.delayed.end();) {
        if (it->due <= now) {
            due.push_back(std::move(*it));
            it = p.delayed.erase(it);
        } else {
            ++it;
        }
    }
    std::sort(due.begin(), due.end(), [](const Delayed& a, const Delayed& b) {
        return a.due != b.due ? a.due < b.due : a.seq < b.seq;
    });
    return due;
}

// Moves what is due on thread-pool and serialized ports into their queues of callbacks, readies the
// ports and notes the monitors to tell. Caller holds mu.
void promote_async_locked(TaskQueueState& st, Clock::time_point now) {
    for (auto it = st.exec_ports.begin(); it != st.exec_ports.end();) {
        std::shared_ptr<Port> p = it->lock();
        if (p == nullptr) {
            it = st.exec_ports.erase(it);
            continue;
        }
        ++it;
        if (p->delayed.empty()) {
            continue;
        }
        for (Delayed& d : extract_due_locked(*p, now)) {
            p->tasks.push_back(d.task);
            queue_ready_locked(st, p);
            for (const Monitor& m : d.owner->monitors) {
                st.notices.push_back(Notice{m, d.owner.get(), d.port});
            }
        }
    }
}

// What a worker does next; plain data only.
enum class StepKind { Exit, Run, Notify, Wait };
struct Step {
    StepKind kind{StepKind::Wait};
    Task task{};
    Port* serial{nullptr};  // the serialized port `task` belongs to
    Notice notice{};
    DWORD wait_ms{INFINITE};
};

// Decides the next step under the lock; everything with a destructor ends here, before guest code runs.
Step next_step(TaskQueueState& st) {
    Step s;
    std::lock_guard lk{st.mu};
    if (st.closing) {
        s.kind = StepKind::Exit;
        return s;
    }
    const Clock::time_point now = Clock::now();
    promote_async_locked(st, now);
    if (!st.notices.empty()) {
        s.kind = StepKind::Notify;
        s.notice = st.notices.front();
        st.notices.pop_front();
        return s;
    }
    while (!st.ready.empty()) {
        std::shared_ptr<Port> p = std::move(st.ready.front());
        st.ready.pop_front();
        if (p->tasks.empty()) {  // drained by a termination meanwhile
            p->busy = false;
            continue;
        }
        s.task = p->tasks.front();
        p->tasks.pop_front();
        s.kind = StepKind::Run;
        if (p->mode == Mode::Serialized) {
            s.serial = p.get();
            st.serial_running[p.get()] = std::move(p);  // busy stays set until the callback has returned
        }
        return s;
    }
    std::optional<Clock::time_point> wake;
    for (const auto& w : st.exec_ports) {
        if (const std::shared_ptr<Port> p = w.lock()) {
            for (const Delayed& d : p->delayed) {
                if (!wake || d.due < *wake) {
                    wake = d.due;
                }
            }
        }
    }
    s.kind = StepKind::Wait;
    if (wake) {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(*wake - now).count();
        s.wait_ms = static_cast<DWORD>(std::clamp<long long>(ms + 1, 1, 60000));
    }
    return s;
}

// A callback of the serialized port `sp` has returned: its next callback, if any, gets its turn.
void finish_serial(TaskQueueState& st, Port* sp) noexcept {
    try {
        std::lock_guard lk{st.mu};
        const auto it = st.serial_running.find(sp);
        if (it == st.serial_running.end()) {
            return;
        }
        const std::shared_ptr<Port> p = std::move(it->second);
        st.serial_running.erase(it);
        p->busy = false;
        if (!p->tasks.empty()) {
            queue_ready_locked(st, p);
        }
    } catch (...) {
    }
}

void maybe_grow(TaskQueueState& st) noexcept;

// The loop of a provider thread. At every call into guest code it holds plain data only.
void worker_loop(TaskQueueState* st) noexcept {
    for (;;) {
        Step s;
        try {
            s = next_step(*st);
        } catch (...) {
            s = Step{};
            s.wait_ms = 10u;
        }
        if (s.kind == StepKind::Exit || exiting(*st)) {
            return;
        }
        if (s.kind == StepKind::Run) {
            maybe_grow(*st);
            s.task.run(false);
            if (s.serial != nullptr) {
                finish_serial(*st, s.serial);
            }
        } else if (s.kind == StepKind::Notify) {
            s.notice.monitor.callback(s.notice.monitor.context, s.notice.queue, s.notice.port);
        } else {
            HANDLE handles[3];
            DWORD n = 0;
            if (st->exit_event != nullptr) {
                handles[n++] = st->exit_event;
            }
            const DWORD stop_index = n;
            handles[n++] = st->stop;
            handles[n++] = st->sem;
            st->idle.fetch_add(1u, std::memory_order_acq_rel);
            const DWORD r = WaitForMultipleObjects(n, handles, FALSE, s.wait_ms);
            st->idle.fetch_sub(1u, std::memory_order_acq_rel);
            if (r == WAIT_OBJECT_0 + stop_index || (st->exit_event != nullptr && r == WAIT_OBJECT_0) || r == WAIT_FAILED) {
                return;
            }
        }
    }
}

// The entry of a provider thread (GuestProcessServices::create_provider_thread).
void worker_main(void* context) {
    auto* const st = static_cast<TaskQueueState*>(context);
    worker_loop(st);
    st->workers_alive.fetch_sub(1u, std::memory_order_acq_rel);  // the last access
}

// Starts one worker; false (nothing started) if the process refuses. `why` gets the reason.
bool start_worker(TaskQueueState& st, core::ErrorCategory* category, std::string* why) noexcept {
    st.workers_alive.fetch_add(1u, std::memory_order_acq_rel);
    try {
        const core::Status r = st.process->create_provider_thread(&worker_main, &st, "pz-task-queue");
        if (r.has_value()) {
            return true;
        }
        if (category != nullptr) {
            *category = r.error().category;
        }
        if (why != nullptr) {
            *why = std::string{r.error().message};
        }
    } catch (...) {
        if (category != nullptr) {
            *category = core::ErrorCategory::OutOfMemory;
        }
    }
    st.workers_alive.fetch_sub(1u, std::memory_order_acq_rel);
    return false;
}

// Another worker when more callbacks are ready than workers are idle (best effort).
void maybe_grow(TaskQueueState& st) noexcept {
    try {
        {
            std::lock_guard lk{st.mu};
            if (st.closing || st.process == nullptr || st.sem == nullptr || st.workers_alive.load() >= kMaxWorkers ||
                st.ready.size() <= st.idle.load(std::memory_order_acquire)) {
                return;
            }
        }
        if (!exiting(st)) {
            (void)start_worker(st, nullptr, nullptr);
        }
    } catch (...) {
    }
}

// Before a callback is queued on a thread-pool or serialized port: the semaphore and the first worker
// exist. S_OK, kEAbort when the guest is exiting, or the failure to give the caller (recorded).
HRESULT ensure_workers(TaskQueueState& st) {
    if (exiting(st)) {
        return kEAbort;
    }
    {
        std::lock_guard lk{st.mu};
        if (st.process == nullptr) {
            // Recorded below, outside the lock.
        } else if (st.workers_alive.load(std::memory_order_acquire) > 0u && st.sem != nullptr) {
            return S_OK;
        } else if (st.sem == nullptr) {
            st.sem = CreateSemaphoreW(nullptr, 0, 0x7FFFFFFF, nullptr);
            st.stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (st.sem == nullptr || st.stop == nullptr) {
                if (st.sem != nullptr) {
                    (void)CloseHandle(st.sem);
                    st.sem = nullptr;
                }
                if (st.stop != nullptr) {
                    (void)CloseHandle(st.stop);
                    st.stop = nullptr;
                }
                return E_OUTOFMEMORY;
            }
        }
    }
    if (st.process == nullptr) {
        detail::gap(kGapNoThreads);
        return kENotImpl;
    }
    core::ErrorCategory category = core::ErrorCategory::None;
    std::string why;
    if (start_worker(st, &category, &why)) {
        return S_OK;
    }
    if (category == core::ErrorCategory::InvalidState) {
        return kEAbort;  // no guest, or it is exiting
    }
    detail::gap("task queue: provider thread could not be created: " + why);
    return category == core::ErrorCategory::OutOfMemory ? E_OUTOFMEMORY : kENotImpl;
}

// Delivers `t` to port `port` of `q` (xasync.rs `deliver`): queued on a manual port, handed to the
// workers on a thread-pool or serialized one, run now on an immediate one; then the queue's monitors
// hear of it. Caller holds `lk`; it is released here.
void deliver(std::unique_lock<std::mutex>& lk, TaskQueueState& st, const std::shared_ptr<Queue>& q, std::uint32_t port,
             Task t) {
    const std::shared_ptr<Port> pp = q->ports[port];
    Port& p = *pp;
    const std::vector<Monitor> monitors = q->monitors;
    const bool inline_run = p.mode == Mode::Immediate;
    const bool pooled = is_async(p.mode);
    if (!inline_run) {
        p.tasks.push_back(t);
        if (pooled) {
            queue_ready_locked(st, pp);
        } else {
            st.cv.notify_all();
        }
    }
    lk.unlock();
    if (pooled) {
        maybe_grow(st);
    }
    if (inline_run) {
        t.run(false);
    }
    tell_monitors(q, port, monitors);
}

// xasync.rs `Queue::submit`.
HRESULT submit(TaskQueueState& st, const std::shared_ptr<Queue>& q, std::uint32_t port, std::uint32_t delay_ms, Task t) {
    if (port > kCompletion) {
        return kEInvalidArg;
    }
    if (is_async(q->ports[port]->mode)) {
        if (const HRESULT hr = ensure_workers(st); hr != S_OK) {
            return hr;
        }
    }
    std::unique_lock lk{st.mu};
    if (q->terminated) {
        return kEAbort;
    }
    Port& p = *q->ports[port];
    if (delay_ms == 0u) {
        deliver(lk, st, q, port, t);
        return S_OK;
    }
    if (p.mode == Mode::Immediate) {
        lk.unlock();
        detail::gap(kGapDelayedImmediate);
        return kENotImpl;
    }
    p.delayed.push_back(Delayed{Clock::now() + std::chrono::milliseconds{delay_ms}, st.next_seq++, port, t, q});
    st.cv.notify_all();  // a dispatcher waiting on this port looks at its deadline again
    if (is_async(p.mode)) {
        (void)ReleaseSemaphore(st.sem, 1, nullptr);  // an idle worker looks at its deadline again
    }
    return S_OK;
}


// ---- task queues ------------------------------------------------------------------------------------

// 0x60 XTaskQueueCreate(work mode, completion mode, out handle)
HRESULT WINAPI m_create(void* /*self*/, std::uint32_t work, std::uint32_t completion, const void** out) noexcept {
    try {
        TaskQueueState* const st = state();
        if (st == nullptr) {
            return kEUnexpected;
        }
        if (work > 3u || completion > 3u || out == nullptr) {
            return kEInvalidArg;
        }
        auto q = std::make_shared<Queue>();
        std::lock_guard lk{st->mu};
        q->ports[kWork] = make_port_locked(*st, static_cast<Mode>(work));
        q->ports[kCompletion] = make_port_locked(*st, static_cast<Mode>(completion));
        *out = add_handle_locked(*st, q);
        return S_OK;
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

// 0x68 XTaskQueueCreateComposite(work port, completion port, out handle)
HRESULT WINAPI m_create_composite(void* /*self*/, const void* work, const void* completion, const void** out) noexcept {
    try {
        TaskQueueState* const st = state();
        if (st == nullptr) {
            return kEUnexpected;
        }
        if (work == nullptr || completion == nullptr || out == nullptr) {
            return kEInvalidArg;
        }
        std::lock_guard lk{st->mu};
        auto w = find_port_locked(*st, work);
        auto c = find_port_locked(*st, completion);
        if (w == nullptr || c == nullptr) {
            return kEInvalidArg;
        }
        auto q = std::make_shared<Queue>();
        q->ports[kWork] = std::move(w);
        q->ports[kCompletion] = std::move(c);
        *out = add_handle_locked(*st, q);
        return S_OK;
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

// 0x70 XTaskQueueGetPort(queue, port, out port handle)
HRESULT WINAPI m_get_port(void* /*self*/, const void* handle, std::uint32_t port, const void** out) noexcept {
    try {
        TaskQueueState* const st = state();
        if (st == nullptr) {
            return kEUnexpected;
        }
        Resolved r;
        {
            std::lock_guard lk{st->mu};
            r = resolve_locked(*st, handle);
        }
        if (r.q == nullptr || port > kCompletion || out == nullptr) {
            return kEInvalidArg;
        }
        *out = r.q->ports[port].get();
        return S_OK;
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

// 0x78 XTaskQueueDuplicateHandle(queue, out handle)
HRESULT WINAPI m_duplicate(void* /*self*/, const void* handle, const void** out) noexcept {
    try {
        TaskQueueState* const st = state();
        if (st == nullptr) {
            return kEUnexpected;
        }
        std::unique_lock lk{st->mu};
        const Resolved r = resolve_locked(*st, handle);
        if (r.q == nullptr || out == nullptr) {
            return kEInvalidArg;
        }
        *out = add_handle_locked(*st, r.q);
        return S_OK;
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

// 0x88 XTaskQueueCloseHandle(queue): the queue ends with its last handle. Work still queued is
// dropped, never run (xasync.rs: the handle's reference is dropped).
void WINAPI m_close(void* /*self*/, const void* handle) noexcept {
    try {
        TaskQueueState* const st = state();
        if (st == nullptr || handle == nullptr) {
            return;
        }
        std::shared_ptr<Queue> dropped;
        {
            std::lock_guard lk{st->mu};
            const auto it = st->handles.find(handle);
            if (it == st->handles.end()) {
                return;
            }
            if (it->second->handles > 0u) {
                --it->second->handles;
            }
            if (it->second->handles == 0u) {
                dropped = std::move(it->second);
                st->handles.erase(it);
            }
        }
    } catch (...) {
    }
}

// 0x80 XTaskQueueDispatch(queue, port, timeout ms): runs one callback of a manual port on this thread;
// false if none came in time, or none can come (the queue was terminated, which also ends a wait
// under way).
bool WINAPI m_dispatch(void* /*self*/, const void* handle, std::uint32_t port, std::uint32_t timeout_ms) noexcept {
    try {
        TaskQueueState* const st = state();
        if (st == nullptr) {
            return false;
        }
        std::unique_lock lk{st->mu};
        const Resolved r = resolve_locked(*st, handle);
        if (r.q == nullptr || port > kCompletion) {
            return false;
        }
        const std::shared_ptr<Queue> q = r.q;
        const std::shared_ptr<Port> p = q->ports[port];
        if (p->mode != Mode::Manual) {
            return false;
        }
        const bool infinite = timeout_ms == kInfinite;
        const Clock::time_point deadline = Clock::now() + std::chrono::milliseconds{infinite ? 0u : timeout_ms};
        std::vector<Fire> fired;
        Task task{};
        for (;;) {
            promote_due_locked(*p, Clock::now(), fired);
            if (!p->tasks.empty()) {
                task = p->tasks.front();
                p->tasks.pop_front();
                break;
            }
            if (q->terminated || st->closing || timeout_ms == 0u || exiting(*st)) {
                return false;
            }
            std::optional<Clock::time_point> wake;
            for (const Delayed& d : p->delayed) {
                if (!wake || d.due < *wake) {
                    wake = d.due;
                }
            }
            if (!infinite) {
                if (Clock::now() >= deadline) {
                    return false;
                }
                wake = wake ? std::min(*wake, deadline) : deadline;
            }
            // In slices, so that the exit event is looked at.
            const Clock::time_point slice = Clock::now() + kWaitSlice;
            st->cv.wait_until(lk, wake ? std::min(*wake, slice) : slice);
        }
        lk.unlock();
        for (const Fire& f : fired) {
            tell_monitors(f.queue, f.port, f.monitors);
        }
        task.run(false);
        return true;
    } catch (...) {
        return false;
    }
}

HRESULT submit_with_delay(const void* handle, std::uint32_t port, std::uint32_t delay_ms, void* context, Callback callback) {
    TaskQueueState* const st = state();
    if (st == nullptr) {
        return kEUnexpected;
    }
    Resolved r;
    {
        std::lock_guard lk{st->mu};
        r = resolve_locked(*st, handle);
    }
    if (r.q == nullptr || callback == nullptr) {
        return kEInvalidArg;
    }
    return submit(*st, r.q, port, delay_ms, Task{context, callback});
}

// 0x90 XTaskQueueSubmitCallback(queue, port, context, callback)
HRESULT WINAPI m_submit(void* /*self*/, const void* handle, std::uint32_t port, void* context, Callback callback) noexcept {
    try {
        return submit_with_delay(handle, port, 0u, context, callback);
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

// 0x98 XTaskQueueSubmitDelayedCallback(queue, port, delay ms, context, callback)
HRESULT WINAPI m_submit_delayed(void* /*self*/, const void* handle, std::uint32_t port, std::uint32_t delay_ms, void* context,
                                Callback callback) noexcept {
    try {
        return submit_with_delay(handle, port, delay_ms, context, callback);
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

// 0xb0 XTaskQueueTerminate(queue, wait, context, callback): cancels what is still queued or waiting
// out a delay (callbacks see `canceled`), refuses new work, ends dispatch waits, then calls `callback`.
// Nothing runs on another thread, so the call is over when it returns whatever `wait` says.
HRESULT WINAPI m_terminate(void* /*self*/, const void* handle, bool /*wait*/, void* context,
                           TerminatedCallback callback) noexcept {
    try {
        TaskQueueState* const st = state();
        if (st == nullptr) {
            return kEUnexpected;
        }
        std::vector<Task> pending;
        {
            std::unique_lock lk{st->mu};
            const Resolved r = resolve_locked(*st, handle);
            if (r.q == nullptr) {
                return kEInvalidArg;
            }
            r.q->terminated = true;
            for (const auto& p : r.q->ports) {
                for (const Task& t : p->tasks) {
                    pending.push_back(t);
                }
                p->tasks.clear();
            }
            std::vector<Delayed> mine;
            for (const auto& p : r.q->ports) {
                for (auto it = p->delayed.begin(); it != p->delayed.end();) {
                    if (it->owner == r.q) {
                        mine.push_back(std::move(*it));
                        it = p->delayed.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            std::sort(mine.begin(), mine.end(), [](const Delayed& a, const Delayed& b) { return a.seq < b.seq; });
            for (const Delayed& d : mine) {
                pending.push_back(d.task);
            }
            st->cv.notify_all();
        }
        for (const Task& t : pending) {
            t.run(true);
        }
        if (callback != nullptr) {
            callback(context);
        }
        return S_OK;
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

// 0xb8 XTaskQueueRegisterMonitor(queue, context, callback, out token)
HRESULT WINAPI m_register_monitor(void* /*self*/, const void* handle, void* context, MonitorCallback callback,
                                  std::uint64_t* token) noexcept {
    try {
        TaskQueueState* const st = state();
        if (st == nullptr) {
            return kEUnexpected;
        }
        std::unique_lock lk{st->mu};
        const Resolved r = resolve_locked(*st, handle);
        if (r.q == nullptr || callback == nullptr || token == nullptr) {
            return kEInvalidArg;
        }
        const std::uint64_t id = st->next_token++;
        r.q->monitors.push_back(Monitor{id, context, callback});
        *token = id;
        return S_OK;
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

// 0xc0 XTaskQueueUnregisterMonitor(queue, token)
void WINAPI m_unregister_monitor(void* /*self*/, const void* handle, std::uint64_t token) noexcept {
    try {
        TaskQueueState* const st = state();
        if (st == nullptr) {
            return;
        }
        std::lock_guard lk{st->mu};
        const Resolved r = resolve_locked(*st, handle);
        if (r.q != nullptr) {
            auto& v = r.q->monitors;
            v.erase(std::remove_if(v.begin(), v.end(), [&](const Monitor& m) { return m.token == token; }), v.end());
        }
    } catch (...) {
    }
}

// 0xc8 XTaskQueueGetCurrentProcessTaskQueue(out handle): true with a new handle to the process queue
// (the title's, or the default thread-pool queue made on first use); false once the title cleared it.
bool WINAPI m_get_process_queue(void* /*self*/, const void** out) noexcept {
    try {
        TaskQueueState* const st = state();
        if (st == nullptr) {
            return false;
        }
        {
            std::lock_guard lk{st->mu};
            const Resolved r = resolve_locked(*st, nullptr);
            if (r.q != nullptr) {
                const void* const h = add_handle_locked(*st, r.q);
                if (out != nullptr) {
                    *out = h;
                }
                return true;
            }
        }
        if (out != nullptr) {
            *out = nullptr;
        }
        return false;
    } catch (...) {
        return false;
    }
}

// 0xd0 XTaskQueueSetCurrentProcessTaskQueue(queue): null clears it.
void WINAPI m_set_process_queue(void* /*self*/, const void* handle) noexcept {
    try {
        TaskQueueState* const st = state();
        if (st == nullptr) {
            return;
        }
        std::lock_guard lk{st->mu};
        if (handle == nullptr) {
            st->process_state = 2;
            st->process_queue.reset();
            return;
        }
        const auto it = st->handles.find(handle);
        if (it != st->handles.end()) {
            st->process_queue = it->second;
            st->process_state = 1;
        }
    } catch (...) {
    }
}

// 0xe8: the runtime's debug check that the caller is not a time-critical thread, which every
// runtime call in a title makes first; there is nothing to check here.
void WINAPI m_check_thread(void* /*self*/) noexcept {}

// ---- async blocks -----------------------------------------------------------------------------------

std::atomic_ref<std::uintptr_t> status_word(AsyncBlock* b) noexcept {
    return std::atomic_ref<std::uintptr_t>{b->internal[1]};
}
std::atomic_ref<std::uintptr_t> size_word(AsyncBlock* b) noexcept {
    return std::atomic_ref<std::uintptr_t>{b->internal[2]};
}
HRESULT block_status(AsyncBlock* b) noexcept {
    return static_cast<HRESULT>(static_cast<std::uint32_t>(status_word(b).load(std::memory_order_acquire)));
}
bool zeroed(AsyncBlock* b) noexcept {
    return b->internal[0] == 0 && b->internal[1] == 0 && b->internal[2] == 0 && b->internal[3] == 0;
}

HRESULT call_provider(const Call& c, std::uint32_t op, AsyncBlock* block, std::size_t size, void* buffer) {
    const ProviderData data{block, size, buffer, c.context};
    return c.provider(op, &data);
}

std::shared_ptr<Call> find_call_locked(TaskQueueState& st, const AsyncBlock* block) {
    const auto it = st.calls.find(block);
    return it != st.calls.end() ? it->second : nullptr;
}

// Ends whatever call is filed under `block`: its provider's cleanup runs, unlocked.
void release_block(TaskQueueState& st, AsyncBlock* block) {
    std::shared_ptr<Call> c;
    {
        std::lock_guard lk{st.mu};
        const auto it = st.calls.find(block);
        if (it != st.calls.end()) {
            c = std::move(it->second);
            st.calls.erase(it);
        }
    }
    if (c != nullptr) {
        (void)call_provider(*c, kOpCleanup, block, 0, nullptr);
    }
}

// The completion routine as a task of the completion port (xasync.rs `complete`).
void WINAPI completion_task(void* context, bool /*canceled*/) noexcept {
    auto* const block = static_cast<AsyncBlock*>(context);
    if (block->callback != nullptr) {
        block->callback(block);
    }
}

// xasync.rs `complete_call`: records the result (the first one wins), wakes waiters and queues the
// completion routine on the block's completion port. `call` is or was in flight on `block`.
void complete_call(TaskQueueState& st, const std::shared_ptr<Call>& call, AsyncBlock* block, HRESULT result,
                   std::size_t required_size) {
    if (result == kEPending) {
        return;
    }
    const void* handle = nullptr;
    CompletionRoutine routine = nullptr;
    bool release = false;
    {
        std::lock_guard lk{st.mu};
        if (call->done) {
            return;
        }
        call->done = true;
        // Read before publishing: once the status is set, the title may free the block.
        handle = block->queue;
        routine = block->callback;
        if (result < 0 || required_size == 0u) {
            const auto it = st.calls.find(block);
            if (it != st.calls.end() && it->second == call) {
                st.calls.erase(it);
                release = true;
            }
        }
    }
    if (release) {
        (void)call_provider(*call, kOpCleanup, block, 0, nullptr);
    }
    size_word(block).store(required_size, std::memory_order_release);
    status_word(block).store(static_cast<std::uintptr_t>(static_cast<std::uint32_t>(result)), std::memory_order_release);
    {
        std::lock_guard lk{st.mu};
        call->published = true;
    }
    st.cv.notify_all();
    if (routine == nullptr) {
        return;
    }
    const Task task{block, &completion_task};
    Resolved r;
    {
        std::lock_guard lk{st.mu};
        r = resolve_locked(st, handle);
    }
    if (r.q != nullptr && submit(st, r.q, kCompletion, 0u, task) == S_OK) {
        return;
    }
    task.run(true);  // refused (the queue was terminated): the routine runs here (xasync.rs)
}

// The task XAsyncSchedule puts on the work port.
void WINAPI work_task(void* context, bool canceled) noexcept {
    auto* const item = static_cast<WorkItem*>(context);
    TaskQueueState* const st = state();
    if (st == nullptr) {
        delete item;
        return;
    }
    std::unique_ptr<WorkItem> owned{item};
    bool current = false;
    {
        std::lock_guard lk{st->mu};
        st->live_work.erase(item);
        current = find_call_locked(*st, item->block) == item->call;
    }
    if (!current) {
        return;
    }
    try {
        const HRESULT hr = canceled ? kEAbort : call_provider(*item->call, kOpDoWork, item->block, 0, nullptr);
        complete_call(*st, item->call, item->block, hr, 0u);
    } catch (...) {
    }
}

// 0x48 XAsyncSchedule(block, delay ms): queues the provider's DoWork on the block's work port.
HRESULT async_schedule(AsyncBlock* block, std::uint32_t delay_ms) {
    TaskQueueState* const st = state();
    if (st == nullptr) {
        return kEUnexpected;
    }
    if (block == nullptr) {
        return kEInvalidArg;
    }
    std::shared_ptr<Call> call;
    Resolved r;
    {
        std::lock_guard lk{st->mu};
        call = find_call_locked(*st, block);
        if (call == nullptr) {
            return kEInvalidArg;
        }
        r = resolve_locked(*st, block->queue);
    }
    if (r.q == nullptr) {
        return kEInvalidArg;
    }
    auto* const item = new WorkItem{call, block};
    {
        std::lock_guard lk{st->mu};
        try {
            st->live_work.insert(item);
        } catch (...) {
            delete item;
            return E_OUTOFMEMORY;
        }
    }
    const HRESULT hr = submit(*st, r.q, kWork, delay_ms, Task{item, &work_task});
    if (hr < 0) {
        // Refused, so the task never runs.
        std::lock_guard lk{st->mu};
        st->live_work.erase(item);
        delete item;
    }
    return hr;
}

HRESULT WINAPI m_schedule(void* /*self*/, AsyncBlock* block, std::uint32_t delay_ms) noexcept {
    try {
        return async_schedule(block, delay_ms);
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

// 0x38 XAsyncBegin(block, context, identity, identity name, provider)
HRESULT async_begin(AsyncBlock* block, void* context, const void* identity, Provider provider) {
    TaskQueueState* const st = state();
    if (st == nullptr) {
        return kEUnexpected;
    }
    if (provider == nullptr || block == nullptr) {
        return kEInvalidArg;
    }
    bool left_behind = false;
    {
        std::lock_guard lk{st->mu};
        if (const auto left = find_call_locked(*st, block); left != nullptr) {
            // Calls are filed by block address, and one that succeeded stays filed until its result is
            // taken. A title that never takes it and frees the block may get the same address for its
            // next one, which it zeroes as every new block must be; the block of a result left behind
            // never reads zero (it holds the result's size). So this is a new block, and the call left
            // behind ends here. A call in flight keeps its address, and a block still holding a result
            // is in use (xasync.rs `XAsyncBegin`).
            if (!(left->done && zeroed(block))) {
                return kEInvalidArg;
            }
            left_behind = true;
        }
    }
    if (left_behind) {
        release_block(*st, block);
    }
    status_word(block).store(static_cast<std::uintptr_t>(static_cast<std::uint32_t>(kEPending)), std::memory_order_release);
    size_word(block).store(0u, std::memory_order_release);
    auto call = std::make_shared<Call>();
    call->provider = provider;
    call->context = context;
    call->identity = identity;
    {
        std::lock_guard lk{st->mu};
        st->calls[block] = call;
    }
    // A failed begin fails the call, so the completion routine still runs.
    const HRESULT hr = call_provider(*call, kOpBegin, block, 0, nullptr);
    if (hr < 0) {
        complete_call(*st, call, block, hr, 0u);
    }
    return S_OK;
}

HRESULT WINAPI m_begin(void* /*self*/, AsyncBlock* block, void* context, const void* identity, const char* /*name*/,
                       Provider provider) noexcept {
    try {
        return async_begin(block, context, identity, provider);
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

// 0x18 XAsyncGetStatus(block, wait)
HRESULT WINAPI m_get_status(void* /*self*/, AsyncBlock* block, bool wait) noexcept {
    try {
        TaskQueueState* const st = state();
        if (st == nullptr) {
            return kEUnexpected;
        }
        if (block == nullptr) {
            return kEInvalidArg;
        }
        if (wait) {
            std::unique_lock lk{st->mu};
            if (const auto call = find_call_locked(*st, block); call != nullptr) {
                while (!call->published && !st->closing && !exiting(*st)) {
                    st->cv.wait_for(lk, kWaitSlice);
                }
            }
        }
        return block_status(block);
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

// 0x20 XAsyncGetResultSize(block, out size): any non-negative completion carries a result.
HRESULT WINAPI m_get_result_size(void* /*self*/, AsyncBlock* block, std::size_t* out) noexcept {
    if (block == nullptr || out == nullptr) {
        return kEInvalidArg;
    }
    const HRESULT hr = block_status(block);
    if (hr >= 0) {
        *out = size_word(block).load(std::memory_order_acquire);
    }
    return hr;
}

// 0x28 XAsyncCancel(block): asks the provider to cancel; the call fails with E_ABORT unless the
// provider completed it first. A completed call is left alone.
void WINAPI m_cancel(void* /*self*/, AsyncBlock* block) noexcept {
    try {
        TaskQueueState* const st = state();
        if (st == nullptr) {
            return;
        }
        std::shared_ptr<Call> call;
        {
            std::lock_guard lk{st->mu};
            call = find_call_locked(*st, block);
            if (call == nullptr || call->done) {
                return;
            }
        }
        (void)call_provider(*call, kOpCancel, block, 0, nullptr);
        complete_call(*st, call, block, kEAbort, 0u);
    } catch (...) {
    }
}

// 0x50 XAsyncComplete(block, result, required size): records the result of the call in flight.
void WINAPI m_complete(void* /*self*/, AsyncBlock* block, HRESULT result, std::size_t required_size) noexcept {
    try {
        TaskQueueState* const st = state();
        if (st == nullptr) {
            return;
        }
        std::shared_ptr<Call> call;
        {
            std::lock_guard lk{st->mu};
            call = find_call_locked(*st, block);
        }
        if (call != nullptr) {
            complete_call(*st, call, block, result, required_size);
        }
    } catch (...) {
    }
}

// 0x58 XAsyncGetResult(block, identity, buffer size, buffer, out used): has the provider write the
// result into `buffer`, then ends the call.
HRESULT WINAPI m_get_result(void* /*self*/, AsyncBlock* block, const void* identity, std::size_t buffer_size, void* buffer,
                            std::size_t* used) noexcept {
    try {
        TaskQueueState* const st = state();
        if (st == nullptr) {
            return kEUnexpected;
        }
        if (block == nullptr) {
            return kEInvalidArg;
        }
        HRESULT hr = block_status(block);
        const std::size_t size = size_word(block).load(std::memory_order_acquire);
        if (hr < 0 || size == 0u) {
            if (hr >= 0 && used != nullptr) {
                *used = 0u;
            }
            return hr;
        }
        std::shared_ptr<Call> call;
        {
            std::lock_guard lk{st->mu};
            call = find_call_locked(*st, block);
        }
        if (call == nullptr) {
            return kEIllegalMethodCall;
        }
        if (call->identity != identity) {
            return kEInvalidArg;
        }
        if (buffer_size < size || buffer == nullptr) {
            return kENotSufficientBuffer;
        }
        hr = call_provider(*call, kOpGetResult, block, buffer_size, buffer);
        if (used != nullptr) {
            *used = size;
        }
        release_block(*st, block);
        return hr;
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

// What XAsyncRun begins its call with: identifies the call for XAsyncGetResult.
char g_run_identity = 0;

// XAsyncRun's provider: begin schedules the work, do-work calls the title's function (xasync.rs
// `XAsyncRun`); its return value is the call's result.
HRESULT WINAPI run_provider(std::uint32_t op, const ProviderData* data) noexcept {
    try {
        if (op == kOpBegin) {
            return async_schedule(data->block, 0u);
        }
        if (op == kOpDoWork) {
            return reinterpret_cast<WorkFn>(data->context)(data->block);
        }
    } catch (...) {
        return E_OUTOFMEMORY;
    }
    return S_OK;
}

// 0x30 XAsyncRun(block, work): runs `work` on the block's work port as an async call of its own.
HRESULT WINAPI m_run(void* /*self*/, AsyncBlock* block, WorkFn work) noexcept {
    try {
        if (work == nullptr) {
            return kEInvalidArg;
        }
        return async_begin(block, reinterpret_cast<void*>(work), &g_run_identity, &run_provider);
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

HRESULT WINAPI m_query_interface(void* self, const GUID* iid, void** out) noexcept {
    std::size_t n = 0;
    const GUID* const* known = detail::task_queue_iids(&n);
    return detail::query_interface_impl(self, iid, out, known, n);
}

// A call that is already over, for the other areas (xasync.rs `finished_with`): the context is the
// result, owned by the call until its cleanup.
struct FinishedResult {
    HRESULT hr{S_OK};
    std::vector<std::uint8_t> bytes;
};

HRESULT WINAPI finished_provider(std::uint32_t op, const ProviderData* data) noexcept {
    auto* const r = static_cast<FinishedResult*>(data->context);
    if (op == kOpBegin) {
        // Copied out: completing without a result ends the call, and its cleanup frees `r`.
        const HRESULT hr = r->hr;
        const std::size_t size = hr < 0 ? 0u : r->bytes.size();
        m_complete(nullptr, data->block, hr, size);
    } else if (op == kOpGetResult) {
        if (!r->bytes.empty() && data->buffer != nullptr) {
            std::memcpy(data->buffer, r->bytes.data(), r->bytes.size());
        }
    } else if (op == kOpCleanup) {
        delete r;
    }
    return S_OK;
}

// A call that waits for the outside (async_pending): the context is the state below, owned by the call until
// its cleanup.
struct PendingState {
    std::uint64_t token;
    const detail::PendingHooks* hooks;
};

HRESULT WINAPI pending_provider(std::uint32_t op, const ProviderData* data) noexcept {
    auto* const s = static_cast<PendingState*>(data->context);
    if (op == kOpGetResult) {
        s->hooks->get_result(s->token, data->buffer);
    } else if (op == kOpCancel) {
        s->hooks->on_cancel(s->token);
    } else if (op == kOpCleanup) {
        s->hooks->on_cleanup(s->token);
        delete s;
    }
    return S_OK;  // kOpBegin: the call stays in flight
}

}  // namespace

namespace detail {

HRESULT async_finished(void* block, const void* identity, HRESULT hr, const void* bytes, std::size_t size) noexcept {
    FinishedResult* r = nullptr;
    try {
        r = new FinishedResult{};
        r->hr = hr;
        if (hr >= 0 && bytes != nullptr && size != 0u) {
            r->bytes.assign(static_cast<const std::uint8_t*>(bytes), static_cast<const std::uint8_t*>(bytes) + size);
        }
        const HRESULT began = async_begin(static_cast<AsyncBlock*>(block), r, identity, &finished_provider);
        if (began < 0) {
            delete r;  // the call was refused before it took the result
        }
        return began;
    } catch (...) {
        delete r;
        return E_OUTOFMEMORY;
    }
}

HRESULT async_pending(void* block, const void* identity, std::uint64_t token, const PendingHooks* hooks) noexcept {
    if (hooks == nullptr) {
        return kEInvalidArg;
    }
    PendingState* s = nullptr;
    try {
        s = new PendingState{token, hooks};
        const HRESULT began = async_begin(static_cast<AsyncBlock*>(block), s, identity, &pending_provider);
        if (began < 0) {
            delete s;  // refused before the call took the state
        }
        return began;
    } catch (...) {
        delete s;
        return E_OUTOFMEMORY;
    }
}

bool async_complete_pending(void* block, std::uint64_t token, HRESULT hr, std::size_t result_size) noexcept {
    try {
        TaskQueueState* const st = state();
        if (st == nullptr || block == nullptr) {
            return false;
        }
        std::shared_ptr<Call> call;
        {
            std::lock_guard lk{st->mu};
            call = find_call_locked(*st, static_cast<AsyncBlock*>(block));
            // The state is read while the call is still filed: its cleanup runs only after it left the map.
            if (call == nullptr || call->done || call->provider != &pending_provider ||
                static_cast<PendingState*>(call->context)->token != token) {
                return false;
            }
        }
        complete_call(*st, call, static_cast<AsyncBlock*>(block), hr, hr >= 0 ? result_size : 0u);
        return true;
    } catch (...) {
        return false;
    }
}

HRESULT async_get_result(void* block, const void* identity, std::size_t buffer_size, void* buffer, std::size_t* used) noexcept {
    return m_get_result(nullptr, static_cast<AsyncBlock*>(block), identity, buffer_size, buffer, used);
}

HRESULT async_get_result_size(void* block, std::size_t* out) noexcept {
    return m_get_result_size(nullptr, static_cast<AsyncBlock*>(block), out);
}

const void* const* task_queue_table() noexcept {
    static const std::array<const void*, kTableSlots> table = [] {
        auto t = all_missing<kAreaTaskQueue>();
        t[0] = slot(&m_query_interface);
        t[1] = slot(&add_ref);
        t[2] = slot(&release);
        t[3] = slot(&m_get_status);           // 0x18
        t[4] = slot(&m_get_result_size);      // 0x20
        t[5] = slot(&m_cancel);               // 0x28
        t[6] = slot(&m_run);                  // 0x30
        t[7] = slot(&m_begin);                // 0x38
        t[9] = slot(&m_schedule);             // 0x48
        t[10] = slot(&m_complete);            // 0x50
        t[11] = slot(&m_get_result);          // 0x58
        t[12] = slot(&m_create);              // 0x60
        t[13] = slot(&m_create_composite);    // 0x68
        t[14] = slot(&m_get_port);            // 0x70
        t[15] = slot(&m_duplicate);           // 0x78
        t[16] = slot(&m_dispatch);            // 0x80
        t[17] = slot(&m_close);               // 0x88
        t[18] = slot(&m_submit);              // 0x90
        t[19] = slot(&m_submit_delayed);      // 0x98
        t[22] = slot(&m_terminate);           // 0xb0
        t[23] = slot(&m_register_monitor);    // 0xb8
        t[24] = slot(&m_unregister_monitor);  // 0xc0
        t[25] = slot(&m_get_process_queue);   // 0xc8
        t[26] = slot(&m_set_process_queue);   // 0xd0
        t[29] = slot(&m_check_thread);        // 0xe8
        return t;
    }();
    return table.data();
}

}  // namespace detail

}  // namespace pz::abi::console_services
