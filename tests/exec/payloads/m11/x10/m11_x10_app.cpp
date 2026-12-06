// SPDX-License-Identifier: GPL-3.0-or-later
// Fix worker X10: stock /MD console guest for tests/m11/m11_x10_tests.cpp - SuspendThread of another guest thread
// stops it only where it holds nothing of the host's (V3B-18 / V3B-20). Every mode prints deterministic lines, so the
// native and the guest output compare byte for byte; lines starting with "LATENCY " carry timings and are not
// compared (the test reports them).
//
//   ok                                second guest of every runner
//   lat <kind> <pairs>                SuspendThread+ResumeThread pairs on a worker that <kind>s: spin (guest code),
//                                     sleep (Sleep), wait (WaitForSingleObject), cs (a contended critical section),
//                                     cv (SleepConditionVariableCS), fls (a FlsGetValue loop), printf (an fprintf
//                                     loop on a NUL stream). Checks the native results; prints the median latency
//   counts <kind>                     suspend counts on a worker in <kind> (above): nested suspensions, the
//                                     MAXIMUM_SUSPEND_COUNT error, resumes back to zero; exit(4)
//   held <kind> <exit|exitprocess>    a worker looping in <kind> (spin, fls, tls, printf) is suspended; main then
//                                     uses the same services (its own FLS / TLS slot and stream: natively a guest
//                                     lock the worker holds would block it), and ends the process
//   stress <ms> <ret|exit|fault|hang> a sampler suspends one of 4 mixed workers, reads its context and resumes it,
//                                     at about 1 kHz; the process returns (results printed), exits (7), faults or
//                                     never ends (main blocks: the host's timeout ends it)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#pragma warning(disable : 4702)  // unreachable code: several thread bodies never return

#include <algorithm>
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
HANDLE start(F f) {
    auto* p = new F(std::move(f));
    return CreateThread(
        nullptr, 0,
        [](LPVOID v) -> DWORD {
            auto* fp = static_cast<F*>(v);
            (*fp)();
            delete fp;
            return 0;
        },
        p, 0, nullptr);
}

std::uint64_t now_us() {
    static const std::uint64_t f = [] {
        LARGE_INTEGER q{};
        (void)QueryPerformanceFrequency(&q);
        return static_cast<std::uint64_t>(q.QuadPart);
    }();
    LARGE_INTEGER c{};
    (void)QueryPerformanceCounter(&c);
    return static_cast<std::uint64_t>(c.QuadPart) * 1000000ull / f;
}

void busy_us(std::uint64_t us) {
    const std::uint64_t until = now_us() + us;
    while (now_us() < until) {
        YieldProcessor();
    }
}

using GetThreadContextFn = BOOL(WINAPI*)(HANDLE, LPCONTEXT);

// Resolved at run time: a guest without the service still loads (and prints that it is missing).
GetThreadContextFn get_thread_context() {
    return reinterpret_cast<GetThreadContextFn>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetThreadContext")));
}

// ---- Workers ------------------------------------------------------------------------------------------------------

std::atomic<int> g_stop{0};
std::atomic<long long> g_progress{0};
std::atomic<int> g_ready{0};
CRITICAL_SECTION g_cs;
CONDITION_VARIABLE g_cv = CONDITION_VARIABLE_INIT;
HANDLE g_event = nullptr;    // never set until the end
HANDLE g_release = nullptr;  // lets the holder of g_cs go
DWORD g_fls = FLS_OUT_OF_INDEXES;
DWORD g_tls = TLS_OUT_OF_INDEXES;
FILE* g_nul = nullptr;
FILE* g_nul2 = nullptr;  // main's own stream (held)
DWORD g_fls2 = FLS_OUT_OF_INDEXES;
DWORD g_tls2 = TLS_OUT_OF_INDEXES;
volatile std::uintptr_t g_sink = 0;

// One iteration of the loop of `kind` (a short trip through the services the kind names).
void work_once(const char* kind, long long i) {
    if (std::strcmp(kind, "spin") == 0) {
        for (int k = 0; k < 64; ++k) {
            g_sink = g_sink * 31u + static_cast<std::uintptr_t>(k);
        }
    } else if (std::strcmp(kind, "fls") == 0) {
        g_sink = g_sink + reinterpret_cast<std::uintptr_t>(FlsGetValue(g_fls));
    } else if (std::strcmp(kind, "tls") == 0) {
        (void)TlsSetValue(g_tls, reinterpret_cast<void*>(static_cast<std::uintptr_t>(i)));
        g_sink = g_sink + reinterpret_cast<std::uintptr_t>(TlsGetValue(g_tls));
    } else if (std::strcmp(kind, "printf") == 0) {
        if (g_nul != nullptr) {
            (void)std::fprintf(g_nul, "line %lld %s\n", i, "of the fprintf loop");
        }
    } else if (std::strcmp(kind, "heap") == 0) {
        void* p = std::malloc(static_cast<std::size_t>(64 + (i % 512)));
        void* q = std::malloc(100000);  // outside the low-fragmentation heap: the heap lock
        std::free(p);
        std::free(q);
    } else if (std::strcmp(kind, "cs") == 0) {
        EnterCriticalSection(&g_cs);
        g_sink = g_sink + 1u;
        LeaveCriticalSection(&g_cs);
    }
}

bool is_loop_kind(const char* kind) {
    for (const char* k : {"spin", "fls", "tls", "printf", "heap", "cs"}) {
        if (std::strcmp(kind, k) == 0) {
            return true;
        }
    }
    return false;
}

void setup() {
    InitializeCriticalSection(&g_cs);
    g_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_release = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_fls = FlsAlloc(nullptr);
    (void)FlsSetValue(g_fls, reinterpret_cast<void*>(1));
    g_tls = TlsAlloc();
    g_nul = std::fopen("nul", "w");
    g_nul2 = std::fopen("nul", "w");
    g_fls2 = FlsAlloc(nullptr);
    g_tls2 = TlsAlloc();
}

// Starts a worker of `kind` for the latency / counts modes: it either loops (spin, fls, printf, ...) until g_stop or
// blocks (sleep, wait, cs, cv) until released by finish_worker. Returns once it is in its loop / about to block.
HANDLE start_worker(const char* kind) {
    if (std::strcmp(kind, "cs") == 0) {
        // A holder keeps g_cs; the worker blocks in EnterCriticalSection.
        (void)start([] {
            EnterCriticalSection(&g_cs);
            g_ready.store(1);
            (void)WaitForSingleObject(g_release, INFINITE);
            LeaveCriticalSection(&g_cs);
        });
        while (g_ready.load() == 0) Sleep(1);
        HANDLE w = start([] {
            g_ready.store(2);
            EnterCriticalSection(&g_cs);
            LeaveCriticalSection(&g_cs);
        });
        while (g_ready.load() != 2) Sleep(1);
        Sleep(30);
        return w;
    }
    if (std::strcmp(kind, "sleep") == 0) {
        HANDLE w = start([] {
            g_ready.store(1);
            while (g_stop.load() == 0) Sleep(20);
        });
        while (g_ready.load() == 0) Sleep(1);
        Sleep(30);
        return w;
    }
    if (std::strcmp(kind, "wait") == 0) {
        HANDLE w = start([] {
            g_ready.store(1);
            (void)WaitForSingleObject(g_event, INFINITE);
        });
        while (g_ready.load() == 0) Sleep(1);
        Sleep(30);
        return w;
    }
    if (std::strcmp(kind, "cv") == 0) {
        HANDLE w = start([] {
            EnterCriticalSection(&g_cs);
            g_ready.store(1);
            while (g_stop.load() == 0) {
                (void)SleepConditionVariableCS(&g_cv, &g_cs, INFINITE);
            }
            LeaveCriticalSection(&g_cs);
        });
        while (g_ready.load() == 0) Sleep(1);
        Sleep(30);
        return w;
    }
    const std::string k{kind};
    HANDLE w = start([k] {
        for (long long i = 0; g_stop.load(std::memory_order_relaxed) == 0; ++i) {
            work_once(k.c_str(), i);
            g_progress.fetch_add(1, std::memory_order_relaxed);
            if ((i & 0x3FFFLL) == 0x3FFFLL) {
                Sleep(0);  // a cancellation point now and then (the exit ends the worker there)
            }
        }
    });
    while (g_progress.load() < 1000) Sleep(1);
    return w;
}

void finish_worker(const char* kind, HANDLE w) {
    g_stop.store(1);
    if (std::strcmp(kind, "cs") == 0) {
        (void)SetEvent(g_release);
    } else if (std::strcmp(kind, "wait") == 0) {
        (void)SetEvent(g_event);
    } else if (std::strcmp(kind, "cv") == 0) {
        EnterCriticalSection(&g_cs);
        LeaveCriticalSection(&g_cs);
        WakeAllConditionVariable(&g_cv);
    }
    sayf("worker ended=%d", WaitForSingleObject(w, 30000) == WAIT_OBJECT_0 ? 1 : 0);
}

// ---- lat ---------------------------------------------------------------------------------------------------------

int lat(const char* kind, int pairs) {
    setup();
    HANDLE w = start_worker(kind);
    std::vector<std::uint64_t> us;
    us.reserve(static_cast<std::size_t>(pairs));
    int bad_suspend = 0;
    int bad_resume = 0;
    const long long before = g_progress.load();
    for (int i = 0; i < pairs; ++i) {
        const std::uint64_t t0 = now_us();
        const DWORD s = SuspendThread(w);
        const DWORD r = ResumeThread(w);
        us.push_back(now_us() - t0);
        bad_suspend += s != 0u ? 1 : 0;
        bad_resume += r != 1u ? 1 : 0;
        busy_us(20);  // the worker runs on between pairs
    }
    const long long after = g_progress.load();
    sayf("lat %s: pairs=%d suspend!=0: %d resume!=1: %d", kind, pairs, bad_suspend, bad_resume);
    if (is_loop_kind(kind)) {
        sayf("worker progressed=%d", after > before ? 1 : 0);
    }
    finish_worker(kind, w);
    std::sort(us.begin(), us.end());
    sayf("LATENCY %s median_us=%llu p90_us=%llu max_us=%llu", kind,
         static_cast<unsigned long long>(us[us.size() / 2]),
         static_cast<unsigned long long>(us[us.size() * 9 / 10]), static_cast<unsigned long long>(us.back()));
    return 0;
}

// ---- counts --------------------------------------------------------------------------------------------------------

int counts(const char* kind) {
    setup();
    HANDLE w = start_worker(kind);
    sayf("SuspendThread -> %lu", SuspendThread(w));
    sayf("SuspendThread -> %lu", SuspendThread(w));
    sayf("ResumeThread -> %lu", ResumeThread(w));
    DWORD last = 0;
    int n = 1;
    for (; n < 200; ++n) {
        last = SuspendThread(w);
        if (last == static_cast<DWORD>(-1)) {
            break;
        }
    }
    sayf("suspensions until the error: %d, last=%ld error=%lu", n, static_cast<long>(last), GetLastError());
    DWORD r = 0;
    int resumes = 0;
    do {
        r = ResumeThread(w);
        ++resumes;
    } while (r > 1u && r != static_cast<DWORD>(-1) && resumes < 300);
    sayf("resumes to zero: %d, last previous count=%lu", resumes, r);
    sayf("ResumeThread (not suspended) -> %lu", ResumeThread(w));
    finish_worker(kind, w);
    say("main calls exit(4)");
    std::exit(4);
}

// ---- held ----------------------------------------------------------------------------------------------------------

int held(const char* kind, const char* how) {
    setup();
    HANDLE w = start_worker(kind);
    sayf("SuspendThread -> %lu", SuspendThread(w));
    // Main uses the services the suspended worker was in the middle of (none of the host's locks is held by it).
    for (long long i = 0; i < 2000; ++i) {
        (void)FlsSetValue(g_fls2, reinterpret_cast<void*>(static_cast<std::uintptr_t>(i + 1)));
        g_sink = g_sink + reinterpret_cast<std::uintptr_t>(FlsGetValue(g_fls2));
        (void)TlsSetValue(g_tls2, reinterpret_cast<void*>(static_cast<std::uintptr_t>(i + 1)));
        g_sink = g_sink + reinterpret_cast<std::uintptr_t>(TlsGetValue(g_tls2));
        if (g_nul2 != nullptr) {
            (void)std::fprintf(g_nul2, "main %lld\n", i);
        }
    }
    void* p = std::malloc(1000);
    std::free(p);
    (void)FlsGetValue(g_fls);
    say("main used the same services");
    if (std::strcmp(how, "exitprocess") == 0) {
        say("main calls ExitProcess(5)");
        ExitProcess(5);
    }
    say("main calls exit(5)");
    std::exit(5);
}

// ---- stress --------------------------------------------------------------------------------------------------------

struct Worker {
    HANDLE h{nullptr};
    std::atomic<long long> progress{0};
};
Worker g_w[4];
CRITICAL_SECTION g_shared;
CRITICAL_SECTION g_cv_cs;

void cancellation_point(long long i) {
    if ((i & 0xFFLL) == 0) {
        Sleep(0);
    }
}

void stress_workers() {
    InitializeCriticalSection(&g_shared);
    InitializeCriticalSection(&g_cv_cs);
    g_w[0].h = start([] {  // guest compute (Sleep(0) now and then: a cancellation point)
        for (long long i = 0; g_stop.load(std::memory_order_relaxed) == 0; ++i) {
            work_once("spin", i);
            g_w[0].progress.fetch_add(1, std::memory_order_relaxed);
            if ((i & 0xFFFFLL) == 0) {
                Sleep(0);
            }
        }
    });
    g_w[1].h = start([] {  // the runtime's waits
        for (long long i = 0; g_stop.load(std::memory_order_relaxed) == 0; ++i) {
            Sleep(1);
            (void)WaitForSingleObject(g_event, 1);
            EnterCriticalSection(&g_cv_cs);
            (void)SleepConditionVariableCS(&g_cv, &g_cv_cs, 1);
            LeaveCriticalSection(&g_cv_cs);
            g_w[1].progress.fetch_add(1, std::memory_order_relaxed);
        }
    });
    g_w[2].h = start([] {  // stdio, the heap and a lock shared with worker 3
        for (long long i = 0; g_stop.load(std::memory_order_relaxed) == 0; ++i) {
            EnterCriticalSection(&g_shared);
            work_once("printf", i);
            work_once("heap", i);
            LeaveCriticalSection(&g_shared);
            g_w[2].progress.fetch_add(1, std::memory_order_relaxed);
            cancellation_point(i);
        }
    });
    g_w[3].h = start([] {  // FLS / TLS and the shared lock
        for (long long i = 0; g_stop.load(std::memory_order_relaxed) == 0; ++i) {
            EnterCriticalSection(&g_shared);
            for (int k = 0; k < 16; ++k) {
                work_once("fls", i);
                work_once("tls", i);
            }
            LeaveCriticalSection(&g_shared);
            g_w[3].progress.fetch_add(1, std::memory_order_relaxed);
            cancellation_point(i);
        }
    });
    for (Worker& w : g_w) {
        while (w.progress.load() == 0) Sleep(1);
    }
}

struct SamplerResult {
    long long samples{0};
    long long bad_suspend{0};
    long long bad_context{0};
    long long bad_resume{0};
    std::uint64_t max_us{0};
    std::vector<std::uint64_t> us;
};
SamplerResult g_sampled;
std::atomic<int> g_sampler_stop{0};

// About 1 kHz: one Suspend / GetThreadContext / Resume per millisecond, round robin over the workers.
void sampler(GetThreadContextFn gtc) {
    SamplerResult& r = g_sampled;
    r.us.reserve(64000);
    const std::uint64_t t0 = now_us();
    for (long long i = 0; g_sampler_stop.load(std::memory_order_relaxed) == 0; ++i) {
        Sleep(0);  // a cancellation point every sample (the exit ends the sampler there)
        const std::uint64_t due = t0 + static_cast<std::uint64_t>(i) * 1000u;
        while (now_us() < due) {
            Sleep(0);
        }
        HANDLE h = g_w[i % 4].h;
        const std::uint64_t a = now_us();
        const DWORD s = SuspendThread(h);
        alignas(16) CONTEXT c{};
        c.ContextFlags = CONTEXT_CONTROL;
        const BOOL ok = gtc != nullptr ? gtc(h, &c) : FALSE;
        const DWORD rr = ResumeThread(h);
        const std::uint64_t d = now_us() - a;
        if (r.us.size() < r.us.capacity()) {
            r.us.push_back(d);
        }
        r.max_us = std::max(r.max_us, d);
        ++r.samples;
        r.bad_suspend += s != 0u ? 1 : 0;
        r.bad_context += (ok == FALSE || c.Rip == 0u) ? 1 : 0;
        r.bad_resume += rr != 1u ? 1 : 0;
    }
}

int stress(int ms, const char* end) {
    setup();
    const GetThreadContextFn gtc = get_thread_context();
    sayf("GetThreadContext available=%d", gtc != nullptr ? 1 : 0);
    stress_workers();
    HANDLE s = start([gtc] { sampler(gtc); });
    sayf("stress %s: sampling", end);
    if (std::strcmp(end, "ret") != 0) {
        Sleep(static_cast<DWORD>(ms));
        if (std::strcmp(end, "exit") == 0) {
            say("main calls exit(7)");
            std::exit(7);
        }
        if (std::strcmp(end, "fault") == 0) {
            say("main faults");
            *static_cast<volatile int*>(nullptr) = 1;
        }
        say("main blocks");
        for (;;) Sleep(INFINITE);  // natively never ends
    }
    std::vector<long long> before;
    for (Worker& w : g_w) {
        before.push_back(w.progress.load());
    }
    Sleep(static_cast<DWORD>(ms));
    g_sampler_stop.store(1);
    (void)WaitForSingleObject(s, INFINITE);
    int progressed = 0;
    for (std::size_t k = 0; k < 4; ++k) {
        progressed += g_w[k].progress.load() > before[k] ? 1 : 0;
    }
    g_stop.store(1);
    int ended = 0;
    for (Worker& w : g_w) {
        ended += WaitForSingleObject(w.h, 30000) == WAIT_OBJECT_0 ? 1 : 0;
    }
    const SamplerResult& r = g_sampled;
    sayf("samples>=ms/4: %d suspend!=0: %lld context failed: %lld resume!=1: %lld", r.samples >= ms / 4 ? 1 : 0,
         r.bad_suspend, r.bad_context, r.bad_resume);
    sayf("workers progressed: %d ended: %d", progressed, ended);
    std::vector<std::uint64_t> us = r.us;
    std::sort(us.begin(), us.end());
    if (!us.empty()) {
        sayf("LATENCY stress samples=%lld median_us=%llu p99_us=%llu max_us=%llu", r.samples,
             static_cast<unsigned long long>(us[us.size() / 2]),
             static_cast<unsigned long long>(us[us.size() * 99 / 100]), static_cast<unsigned long long>(r.max_us));
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    const char* m = argc > 1 ? argv[1] : "";
    const char* a2 = argc > 2 ? argv[2] : "";
    const char* a3 = argc > 3 ? argv[3] : "";
    if (std::strcmp(m, "ok") == 0) {
        say("ok");
        return 0;
    }
    if (std::strcmp(m, "lat") == 0) {
        return lat(a2, std::max(1, std::atoi(a3)));
    }
    if (std::strcmp(m, "counts") == 0) {
        return counts(a2);
    }
    if (std::strcmp(m, "held") == 0) {
        return held(a2, a3);
    }
    if (std::strcmp(m, "stress") == 0) {
        return stress(std::max(1, std::atoi(a2)), a3);
    }
    say("unknown mode");
    return 2;
}
