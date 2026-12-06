// SPDX-License-Identifier: GPL-3.0-or-later
// Fix worker X12: stock /MD console guest for tests/m11/m11_x12_tests.cpp - the host's end of a guest never waits on
// anything a guest thread holds or keeps busy (V3B-25 / V3B-28), the guest-suspension table is a fixed-capacity leaf
// (V3B-25), threads suspending each other stop at once (V3B-26). Lines starting with "LATENCY " carry timings and
// are not compared with the native run.
//
//   ok                          second guest of every runner
//   hostend <kind>              main sets up <kind> and blocks for ever (natively too: only a time limit ends it):
//                                 envheld  a thread looping SetEnvironmentVariableW (64 MB) is suspended - usually left
//                                          stopped by the 1000 ms fallback inside the runtime's environment lock -
//                                          and another thread then reads the environment (it waits for that lock)
//                                 envhog   a thread loops SetEnvironmentVariableW (8 MB) and is never suspended: it
//                                          keeps the runtime's mutex busy until it is cancelled
//                                 heapheld a thread looping HeapReAlloc of 1-3 MB blocks on the process heap is
//                                          suspended (often inside the heap's locks), another thread then allocates
//   table <n>                   n threads that wait on an event are each suspended and resumed once (their handles
//                               closed); the result of the first SuspendThread that fails is printed. Then they end
//                               and one more thread is suspended and resumed
//   ring <n> <rounds>           n threads, each suspending and resuming the next one <rounds> times, all at once;
//                               main resumes every ring thread when no round completed for 20 ms (a ring of threads
//                               suspending each other can stop all of them, natively too)
//   storm <n> <rounds>          the same, each thread suspending a different other thread every round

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
HANDLE start(F f, SIZE_T stack = 0) {
    auto* p = new F(std::move(f));
    return CreateThread(
        nullptr, stack,
        [](LPVOID v) -> DWORD {
            auto* fp = static_cast<F*>(v);
            (*fp)();
            delete fp;
            return 0;
        },
        p, stack != 0 ? STACK_SIZE_PARAM_IS_A_RESERVATION : 0, nullptr);
}

double now_ms() {
    static const double f = [] {
        LARGE_INTEGER q{};
        (void)QueryPerformanceFrequency(&q);
        return static_cast<double>(q.QuadPart);
    }();
    LARGE_INTEGER c{};
    (void)QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) * 1000.0 / f;
}

[[noreturn]] void block_forever() {
    say("main blocks");
    const HANDLE never = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    for (;;) {
        (void)WaitForSingleObject(never, INFINITE);
    }
}

// ---- hostend -------------------------------------------------------------------------------------------------------

wchar_t* g_big = nullptr;

void make_big(std::size_t mb) {
    const std::size_t n = mb / 2u * 1024u * 1024u;
    g_big = static_cast<wchar_t*>(std::malloc((n + 1u) * sizeof(wchar_t)));
    for (std::size_t i = 0; i < n; ++i) {
        g_big[i] = L'x';
    }
    g_big[n] = 0;
}

void env_loop() {
    for (unsigned i = 1;; ++i) {
        (void)SetEnvironmentVariableW(L"X12_BIG", g_big);
        if (i % 8u == 0u) {
            SleepEx(0, FALSE);  // a cancellation point now and then
        }
    }
}

void heap_loop() {
    const HANDLE heap = GetProcessHeap();
    for (;;) {
        void* p = HeapAlloc(heap, 0, 1u << 20);
        for (SIZE_T n = 2u << 20; p != nullptr && n <= (3u << 20); n += 1u << 20) {
            void* q = HeapReAlloc(heap, 0, p, n);
            if (q == nullptr) {
                break;
            }
            p = q;
        }
        if (p != nullptr) {
            (void)HeapFree(heap, 0, p);
        }
    }
}

int hostend(const char* kind) {
    if (std::strcmp(kind, "envheld") == 0 || std::strcmp(kind, "envhog") == 0) {
        const bool suspend = std::strcmp(kind, "envheld") == 0;
        make_big(suspend ? 64u : 8u);  // 64 MB: the victim is nearly always inside the lock
        HANDLE v = start([] { env_loop(); });
        Sleep(200);
        if (suspend) {
            const DWORD r = SuspendThread(v);
            sayf("victim suspended: %d", r == 0u ? 1 : 0);
            (void)start([] {
                wchar_t b[8];
                (void)GetEnvironmentVariableW(L"PATH", b, 8u);  // waits while the victim holds the lock
            });
        } else {
            say("victim keeps the environment busy");
        }
        block_forever();
    }
    if (std::strcmp(kind, "heapheld") == 0) {
        HANDLE v = start([] { heap_loop(); });
        Sleep(200);
        const DWORD r = SuspendThread(v);
        sayf("victim suspended: %d", r == 0u ? 1 : 0);
        (void)start([] {
            void* p = std::malloc(1u << 20);  // may wait while the victim holds a heap lock
            std::free(p);
        });
        block_forever();
    }
    say("unknown kind");
    return 2;
}

// ---- table ---------------------------------------------------------------------------------------------------------

int table(int n) {
    const HANDLE gate = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::atomic<int> ended{0};
    int created = 0;
    int refused = 0;
    int first_refused = -1;
    DWORD first_error = 0;
    int bad_resume = 0;
    for (int i = 0; i < n; ++i) {
        HANDLE t = start(
            [gate, &ended] {
                (void)WaitForSingleObject(gate, INFINITE);
                ended.fetch_add(1);
            },
            64u * 1024u);
        if (t == nullptr) {
            break;
        }
        ++created;
        const DWORD r = SuspendThread(t);
        if (r == static_cast<DWORD>(-1)) {
            if (first_refused < 0) {
                first_refused = i;
                first_error = GetLastError();
            }
            ++refused;
        } else if (ResumeThread(t) != 1u) {
            ++bad_resume;
        }
        CloseHandle(t);
    }
    sayf("table: created=%d first_refused=%d error=%lu refused=%d bad_resume=%d", created == n ? 1 : 0,
         first_refused, first_error, refused, bad_resume);
    SetEvent(gate);
    while (ended.load() < created) {
        Sleep(1);
    }
    // The threads that were recorded have ended: there is room again.
    const HANDLE again = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE t = start([again] { (void)WaitForSingleObject(again, INFINITE); }, 64u * 1024u);
    const DWORD r = SuspendThread(t);
    const DWORD rr = ResumeThread(t);
    SetEvent(again);
    (void)WaitForSingleObject(t, INFINITE);
    sayf("after: suspend=%ld resume=%ld", static_cast<long>(r), static_cast<long>(rr));
    return 0;
}

// ---- ring / storm --------------------------------------------------------------------------------------------------

struct Ring {
    HANDLE h[8]{};
    int n{0};
    int rounds{0};
    bool storm{false};
    HANDLE gate{nullptr};
    std::atomic<long> progress{0};
    std::atomic<int> done{0};
};
Ring g_ring;

DWORD WINAPI ring_thread(LPVOID p) {
    const int i = static_cast<int>(reinterpret_cast<INT_PTR>(p));
    Ring& g = g_ring;
    (void)WaitForSingleObject(g.gate, INFINITE);
    for (int r = 0; r < g.rounds; ++r) {
        const int j = g.storm ? (i + 1 + r % (g.n - 1)) % g.n : (i + 1) % g.n;
        (void)SuspendThread(g.h[j]);
        (void)ResumeThread(g.h[j]);
        g.progress.fetch_add(1);
    }
    g.done.fetch_add(1);
    return 0;
}

int ring(int n, int rounds, bool storm) {
    Ring& g = g_ring;
    g.n = n < 2 ? 2 : (n > 8 ? 8 : n);
    g.rounds = rounds;
    g.storm = storm;
    g.gate = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    for (int i = 0; i < g.n; ++i) {
        g.h[i] = CreateThread(nullptr, 0, ring_thread, reinterpret_cast<LPVOID>(static_cast<INT_PTR>(i)), 0, nullptr);
    }
    const double t0 = now_ms();
    SetEvent(g.gate);
    long last = -1;
    double last_change = now_ms();
    int rescues = 0;
    bool gave_up = false;
    while (g.done.load() < g.n) {
        Sleep(1);
        const long p = g.progress.load();
        const double t = now_ms();
        if (p != last) {
            last = p;
            last_change = t;
        } else if (t - last_change > 20.0) {
            for (int i = 0; i < g.n; ++i) {
                for (DWORD c = ResumeThread(g.h[i]); c != static_cast<DWORD>(-1) && c > 1u; c = ResumeThread(g.h[i])) {
                }
            }
            ++rescues;
            last_change = t;
        }
        if (t - t0 > 60000.0) {
            gave_up = true;
            break;
        }
    }
    const double ms = now_ms() - t0;
    int joined = 0;
    for (int i = 0; i < g.n && !gave_up; ++i) {
        joined += WaitForSingleObject(g.h[i], 30000) == WAIT_OBJECT_0 ? 1 : 0;
    }
    sayf("%s n=%d rounds=%d done=%d joined=%d", storm ? "storm" : "ring", g.n, rounds, g.done.load() == g.n ? 1 : 0,
         joined);
    sayf("LATENCY %s ms=%.1f rescues=%d", storm ? "storm" : "ring", ms, rescues);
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
    if (std::strcmp(m, "hostend") == 0) {
        return hostend(a2);
    }
    if (std::strcmp(m, "table") == 0) {
        return table(std::max(1, std::atoi(a2)));
    }
    if (std::strcmp(m, "ring") == 0 || std::strcmp(m, "storm") == 0) {
        return ring(std::atoi(a2), std::max(1, std::atoi(a3)), std::strcmp(m, "storm") == 0);
    }
    say("unknown mode");
    return 2;
}
