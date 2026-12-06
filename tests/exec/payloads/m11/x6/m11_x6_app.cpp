// SPDX-License-Identifier: GPL-3.0-or-later
// Fix worker X6: stock /MD console guest for the differential tests in tests/m11/m11_x6_tests.cpp (private runtime
// only: it imports SuspendThread and the thread-pool functions statically). Every mode prints only deterministic
// lines, so the native and the guest output compare byte for byte.
//
//   ok                                   second guest of every runner
//   susp_wait <exit|exitprocess|ret>     a worker sleeping in a loop is suspended; the main thread ends the process
//   susp_event                           a worker blocked in WaitForSingleObject is suspended; exit
//   susp_compute                         a worker in a compute loop (Sleep(0) every 2^20 iterations) is suspended
//   susp_spin                            as susp_compute without any cancellation point (stranded by design)
//   susp_stdio <exit|exitprocess>        a worker holding the stdout lock (_lock_file) is suspended; exit
//   susp_heap                            a worker looping malloc/free is suspended; exit
//   susp_multi                           suspend counts: SuspendThread / ResumeThread return values; exit with 3
//   susp_main <exit|exitprocess>         a worker suspends the main thread and ends the process itself
//   susp_self                            a thread suspends itself; resumed once; suspends itself again; exit
//   susp_created                         CREATE_SUSPENDED threads: one never resumed (its entry never runs),
//                                        one suspended again and resumed twice (it runs)
//   susp_race                            suspenders, self-suspenders and resumers churn while main exits
//   susp_after                           SuspendThread / ResumeThread on a thread that ended
//   susp_atexit                          an atexit handler suspends a worker
//   susp_fls                             the main thread's FLS callback suspends / resumes a worker (after the kill)
//   tp_try                               TrySubmitThreadpoolCallback: contexts, an environment, nested submits
//   tp_try_null                          TrySubmitThreadpoolCallback with a NULL callback (native reference only)
//   tp_cancel                            WaitForThreadpoolWorkCallbacks(TRUE): pending callbacks are cancelled; the
//                                        work object and the pool stay usable (all of 32 blocking items run at once)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#pragma warning(disable : 4702)  // unreachable code: several thread bodies never return

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

void say(const char* s) {
    DWORD n = 0;
    const std::string l = std::string{s} + "\n";
    (void)WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), l.data(), static_cast<DWORD>(l.size()), &n, nullptr);
}

template <typename... A>
void sayf(const char* fmt, A... a) {
    char b[512];
    (void)std::snprintf(b, sizeof(b), fmt, a...);
    say(b);
}

template <typename F>
HANDLE start(F f, DWORD flags = 0) {
    auto* p = new F(std::move(f));
    return CreateThread(
        nullptr, 0,
        [](LPVOID v) -> DWORD {
            auto* fp = static_cast<F*>(v);
            (*fp)();
            delete fp;
            return 0;
        },
        p, flags, nullptr);
}

[[noreturn]] void end_process(const char* how, int code) {
    if (std::strcmp(how, "exitprocess") == 0) {
        sayf("main calls ExitProcess(%d)", code);
        ExitProcess(static_cast<UINT>(code));
    }
    sayf("main calls exit(%d)", code);
    std::exit(code);
}

// ---- Suspension -----------------------------------------------------------------------------------------------

std::atomic<long long> g_counter{0};
std::atomic<int> g_flag{0};

void compute_loop(bool with_cancellation_point) {
    for (unsigned long long i = 1;; ++i) {
        g_counter.fetch_add(1, std::memory_order_relaxed);
        if (with_cancellation_point && (i & 0xFFFFFu) == 0u) {
            Sleep(0);
        }
    }
}

int susp_wait(const char* how) {
    HANDLE w = start([] {
        for (;;) Sleep(1);
    });
    Sleep(50);
    sayf("SuspendThread -> %lu", SuspendThread(w));
    if (std::strcmp(how, "ret") == 0) {
        say("main returns 96");
        return 96;
    }
    end_process(how, 96);
}

int susp_event() {
    static HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE w = start([] { (void)WaitForSingleObject(ev, INFINITE); });
    Sleep(50);
    sayf("SuspendThread -> %lu", SuspendThread(w));
    end_process("exit", 95);
}

int susp_compute(bool with_cancellation_point) {
    HANDLE w = start([with_cancellation_point] { compute_loop(with_cancellation_point); });
    while (g_counter.load() < 1000) Sleep(1);
    sayf("SuspendThread -> %lu", SuspendThread(w));
    const long long a = g_counter.load();
    Sleep(50);
    const long long b = g_counter.load();
    sayf("frozen=%d", a == b ? 1 : 0);
    end_process("exit", 97);
}

int susp_stdio(const char* how) {
    HANDLE w = start([] {
        _lock_file(stdout);
        g_flag.store(1);
        compute_loop(true);
    });
    while (g_flag.load() == 0) Sleep(1);
    sayf("SuspendThread -> %lu", SuspendThread(w));
    end_process(how, 98);
}

int susp_heap() {
    HANDLE w = start([] {
        for (;;) {
            void* p = std::malloc(64);
            void* q = std::malloc(100000);  // a block outside the low-fragmentation heap: the heap lock
            std::free(p);
            std::free(q);
            g_counter.fetch_add(1);
        }
    });
    while (g_counter.load() < 1000) Sleep(1);
    sayf("SuspendThread -> %lu", SuspendThread(w));
    end_process("exit", 99);
}

int susp_multi() {
    HANDLE w = start([] {
        for (;;) Sleep(1);
    });
    Sleep(20);
    const DWORD r0 = ResumeThread(w);  // not suspended
    const DWORD s1 = SuspendThread(w);
    const DWORD s2 = SuspendThread(w);
    const DWORD s3 = SuspendThread(w);
    const DWORD r1 = ResumeThread(w);
    const DWORD r2 = ResumeThread(w);
    const DWORD s4 = SuspendThread(w);
    const DWORD s5 = SuspendThread(w);
    sayf("resume-running=%lu suspends=%lu,%lu,%lu resumes=%lu,%lu suspends=%lu,%lu", r0, s1, s2, s3, r1, r2, s4, s5);
    // A thread suspended and resumed back to zero runs again.
    HANDLE v = start([] {
        for (;;) {
            g_counter.fetch_add(1);
            Sleep(1);
        }
    });
    Sleep(20);
    (void)SuspendThread(v);
    (void)SuspendThread(v);
    const long long a = g_counter.load();
    Sleep(30);
    const bool frozen = a == g_counter.load();
    const DWORD ra = ResumeThread(v);
    const DWORD rb = ResumeThread(v);
    Sleep(30);
    sayf("frozen=%d resumes=%lu,%lu runs-again=%d", frozen ? 1 : 0, ra, rb, g_counter.load() > a ? 1 : 0);
    // Error results: a process handle and the pseudo process handle are not threads.
    SetLastError(0);
    const DWORD bad = SuspendThread(GetCurrentProcess());
    sayf("SuspendThread(process) -> %ld err=%lu", static_cast<long>(bad), GetLastError());
    SetLastError(0);
    const DWORD badr = ResumeThread(GetCurrentProcess());
    sayf("ResumeThread(process) -> %ld err=%lu", static_cast<long>(badr), GetLastError());
    end_process("exit", 94);
}

HANDLE g_main = nullptr;

int susp_main(const char* how) {
    (void)DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_main, 0, FALSE,
                          DUPLICATE_SAME_ACCESS);
    static std::string route = how;
    CloseHandle(start([] {
        Sleep(50);
        sayf("worker: SuspendThread(main) -> %lu", SuspendThread(g_main));
        if (route == "exitprocess") {
            say("worker calls ExitProcess(100)");
            ExitProcess(100);
        }
        say("worker calls exit(100)");
        std::exit(100);
    }));
    for (;;) Sleep(1);
}

int susp_self() {
    static HANDLE returned = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    static DWORD first = 0xFFFF;
    HANDLE t = start([] {
        first = SuspendThread(GetCurrentThread());
        SetEvent(returned);
        (void)SuspendThread(GetCurrentThread());
        say("self: resumed again (natively never)");
    });
    Sleep(100);
    const DWORD r = ResumeThread(t);
    const bool back = WaitForSingleObject(returned, 10000) == WAIT_OBJECT_0;
    sayf("ResumeThread(self-suspended) -> %lu; its SuspendThread returned %lu (back=%d)", r, first, back ? 1 : 0);
    Sleep(100);
    end_process("exit", 101);
}

int susp_created() {
    HANDLE never = CreateThread(
        nullptr, 0,
        [](LPVOID) -> DWORD {
            say("ENTRY OF A THREAD THAT WAS NEVER RESUMED RAN");
            return 0;
        },
        nullptr, CREATE_SUSPENDED, nullptr);
    HANDLE twice = CreateThread(
        nullptr, 0,
        [](LPVOID) -> DWORD {
            say("entry of the resumed thread ran");
            return 7;
        },
        nullptr, CREATE_SUSPENDED, nullptr);
    const DWORD s = SuspendThread(twice);
    const DWORD r1 = ResumeThread(twice);
    const long long before = g_counter.load();
    (void)before;
    const DWORD sn = SuspendThread(never);
    sayf("created: SuspendThread -> %lu, ResumeThread -> %lu, never: SuspendThread -> %lu", s, r1, sn);
    Sleep(50);
    say("created: the resumed-once thread has not run yet");
    const DWORD r2 = ResumeThread(twice);
    (void)WaitForSingleObject(twice, 10000);
    DWORD code = 0;
    (void)GetExitCodeThread(twice, &code);
    sayf("created: ResumeThread -> %lu, exit code %lu", r2, code);
    DWORD still = 0;
    (void)GetExitCodeThread(never, &still);
    sayf("created: never-resumed thread still active=%d", still == STILL_ACTIVE ? 1 : 0);
    end_process("exit", 102);
}

int susp_race() {
    // Only threads that finished starting are suspended: natively a thread suspended inside its start-up
    // (DLL_THREAD_ATTACH, under the loader lock) deadlocks the exit (measured: 1 of 2 runs hung).
    constexpr int kVictims = 8;
    static HANDLE victims[kVictims];
    for (HANDLE& v : victims) {
        v = start([] {
            g_counter.fetch_add(1);
            for (;;) Sleep(1);
        });
    }
    static HANDLE selfs[4];
    for (HANDLE& s : selfs) {
        s = start([] {
            g_counter.fetch_add(1);
            for (;;) (void)SuspendThread(GetCurrentThread());
        });
    }
    while (g_counter.load() < kVictims + 4) Sleep(1);
    for (int i = 0; i < 4; ++i) {
        CloseHandle(start([i] {
            for (unsigned n = 0;; ++n) {
                HANDLE v = victims[(n + static_cast<unsigned>(i)) % kVictims];
                (void)SuspendThread(v);
                if ((n % 3u) != 0u) (void)ResumeThread(v);
            }
        }));
    }
    CloseHandle(start([] {
        for (;;) {
            for (HANDLE s : selfs) (void)ResumeThread(s);
            Sleep(0);
        }
    }));
    say("race running");
    Sleep(200);
    end_process("exit", 103);
}

int susp_after() {
    HANDLE t = start([] {});
    (void)WaitForSingleObject(t, 10000);
    SetLastError(0);
    const DWORD s = SuspendThread(t);
    const DWORD se = GetLastError();
    SetLastError(0);
    const DWORD r = ResumeThread(t);
    const DWORD re = GetLastError();
    sayf("ended thread: SuspendThread -> %ld err=%lu, ResumeThread -> %ld err=%lu", static_cast<long>(s), se,
         static_cast<long>(r), re);
    return 0;
}

HANDLE g_worker = nullptr;

int susp_atexit() {
    g_worker = start([] {
        for (;;) Sleep(1);
    });
    Sleep(20);
    std::atexit([] { sayf("atexit: SuspendThread(worker) -> %lu", SuspendThread(g_worker)); });
    end_process("exit", 105);
}

int susp_fls() {
    g_worker = start([] {
        for (;;) Sleep(1);
    });
    Sleep(20);
    const DWORD idx = FlsAlloc([](PVOID) {
        SetLastError(0);
        const DWORD s = SuspendThread(g_worker);
        const DWORD se = GetLastError();
        SetLastError(0);
        const DWORD r = ResumeThread(g_worker);
        const DWORD re = GetLastError();
        sayf("fls: SuspendThread(worker) -> %ld err=%lu, ResumeThread -> %ld err=%lu", static_cast<long>(s), se,
             static_cast<long>(r), re);
    });
    FlsSetValue(idx, reinterpret_cast<void*>(1));
    end_process("exit", 104);
}

// ---- Thread pool ----------------------------------------------------------------------------------------------

constexpr int kTryItems = 64;
std::atomic<int> g_ran{0};
std::atomic<int> g_ctx_bad{0};
HANDLE g_done = nullptr;
int g_ctx[kTryItems];

void CALLBACK try_cb(PTP_CALLBACK_INSTANCE, PVOID ctx) {
    auto* p = static_cast<int*>(ctx);
    if (p < g_ctx || p >= g_ctx + kTryItems || *p != static_cast<int>(p - g_ctx)) {
        g_ctx_bad.fetch_add(1);
    }
    if (g_ran.fetch_add(1) + 1 == kTryItems * 3) {
        SetEvent(g_done);
    }
}

void CALLBACK try_nested_cb(PTP_CALLBACK_INSTANCE, PVOID ctx) {
    // A callback submits the next one (a nested submit from a pool thread).
    if (!TrySubmitThreadpoolCallback(&try_cb, ctx, nullptr)) {
        g_ctx_bad.fetch_add(1000);
    }
    try_cb(nullptr, ctx);
}

int tp_try() {
    g_done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    for (int i = 0; i < kTryItems; ++i) g_ctx[i] = i;
    TP_CALLBACK_ENVIRON env;
    InitializeThreadpoolEnvironment(&env);
    int ok = 0;
    for (int i = 0; i < kTryItems; ++i) {
        ok += TrySubmitThreadpoolCallback(&try_cb, &g_ctx[i], nullptr) ? 1 : 0;
        ok += TrySubmitThreadpoolCallback(&try_nested_cb, &g_ctx[i], (i % 2) ? &env : nullptr) ? 1 : 0;
    }
    const bool done = WaitForSingleObject(g_done, 30000) == WAIT_OBJECT_0;
    Sleep(50);
    sayf("submitted=%d all_ran=%d ran=%d ctx_ok=%d", ok, done ? 1 : 0, g_ran.load(), g_ctx_bad.load() == 0 ? 1 : 0);
    DestroyThreadpoolEnvironment(&env);
    return 0;
}

int tp_try_null() {
    SetLastError(0);
    const BOOL r = TrySubmitThreadpoolCallback(nullptr, nullptr, nullptr);
    sayf("TrySubmitThreadpoolCallback(NULL) -> %d err=%lu", r, GetLastError());
    Sleep(500);
    say("still running");
    return 0;
}

HANDLE g_release = nullptr;
std::atomic<int> g_block_done{0};

void CALLBACK block_cb(PTP_CALLBACK_INSTANCE, PVOID, PTP_WORK) {
    (void)WaitForSingleObject(g_release, INFINITE);
    g_block_done.fetch_add(1);
}

std::atomic<int> g_quick{0};
void CALLBACK quick_cb(PTP_CALLBACK_INSTANCE, PVOID, PTP_WORK) {
    g_quick.fetch_add(1);
}

constexpr int kBarrier = 32;
std::atomic<int> g_arrived{0};
HANDLE g_all_arrived = nullptr;
std::atomic<int> g_barrier_timeouts{0};
void CALLBACK barrier_cb(PTP_CALLBACK_INSTANCE, PVOID, PTP_WORK) {
    if (g_arrived.fetch_add(1) + 1 == kBarrier) {
        SetEvent(g_all_arrived);
    }
    if (WaitForSingleObject(g_all_arrived, 60000) != WAIT_OBJECT_0) {
        g_barrier_timeouts.fetch_add(1);
    }
}

int tp_cancel() {
    // 1. Nothing pending: the cancelling wait returns at once.
    PTP_WORK q = CreateThreadpoolWork(&quick_cb, nullptr, nullptr);
    WaitForThreadpoolWorkCallbacks(q, TRUE);
    say("cancel with nothing pending returned");
    // 2. 600 blocking callbacks; the release comes after the cancelling wait began.
    g_release = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    PTP_WORK w = CreateThreadpoolWork(&block_cb, nullptr, nullptr);
    for (int i = 0; i < 600; ++i) SubmitThreadpoolWork(w);
    Sleep(300);
    HANDLE rel = start([] {
        Sleep(300);
        SetEvent(g_release);
    });
    WaitForThreadpoolWorkCallbacks(w, TRUE);
    const int at_return = g_block_done.load();
    Sleep(500);
    const int later = g_block_done.load();
    (void)WaitForSingleObject(rel, INFINITE);
    CloseHandle(rel);
    sayf("blocking: some_cancelled=%d none_after_wait=%d", later < 600 ? 1 : 0, later == at_return ? 1 : 0);
    // 3. The same work object stays usable after a cancellation.
    g_block_done.store(0);
    for (int i = 0; i < 20; ++i) SubmitThreadpoolWork(w);
    WaitForThreadpoolWorkCallbacks(w, FALSE);
    sayf("reused: ran=%d", g_block_done.load());
    CloseThreadpoolWork(w);
    // 4. Quick callbacks cancelled while they run: none runs after the wait returned.
    int stable = 1;
    for (int round = 0; round < 20; ++round) {
        for (int i = 0; i < 200; ++i) SubmitThreadpoolWork(q);
        WaitForThreadpoolWorkCallbacks(q, TRUE);
        const int a = g_quick.load();
        Sleep(5);
        if (g_quick.load() != a) stable = 0;
    }
    sayf("quick: none_after_wait=%d", stable);
    CloseThreadpoolWork(q);
    // 5. The pool's accounting: 32 callbacks that only finish when all 32 run at the same time.
    g_all_arrived = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    PTP_WORK b = CreateThreadpoolWork(&barrier_cb, nullptr, nullptr);
    for (int i = 0; i < kBarrier; ++i) SubmitThreadpoolWork(b);
    WaitForThreadpoolWorkCallbacks(b, FALSE);
    CloseThreadpoolWork(b);
    sayf("barrier: arrived=%d timeouts=%d", g_arrived.load(), g_barrier_timeouts.load());
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        say("usage: m11_x6_app <mode> [args]");
        return 2;
    }
    const std::string m = argv[1];
    const char* a2 = argc > 2 ? argv[2] : "exit";
    if (m == "ok") {
        say("ok");
        return 0;
    }
    if (m == "susp_wait") return susp_wait(a2);
    if (m == "susp_event") return susp_event();
    if (m == "susp_compute") return susp_compute(true);
    if (m == "susp_spin") return susp_compute(false);
    if (m == "susp_stdio") return susp_stdio(a2);
    if (m == "susp_heap") return susp_heap();
    if (m == "susp_multi") return susp_multi();
    if (m == "susp_main") return susp_main(a2);
    if (m == "susp_self") return susp_self();
    if (m == "susp_created") return susp_created();
    if (m == "susp_race") return susp_race();
    if (m == "susp_after") return susp_after();
    if (m == "susp_atexit") return susp_atexit();
    if (m == "susp_fls") return susp_fls();
    if (m == "tp_try") return tp_try();
    if (m == "tp_try_null") return tp_try_null();
    if (m == "tp_cancel") return tp_cancel();
    sayf("unknown mode %s", m.c_str());
    return 2;
}
