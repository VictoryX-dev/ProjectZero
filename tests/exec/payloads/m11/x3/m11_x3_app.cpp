// SPDX-License-Identifier: GPL-3.0-or-later
// Fix worker X3: stock /MD console guest for the differential tests in tests/m11/m11_x3_tests.cpp. Every mode
// prints only deterministic lines (counts, results), so the native and the guest output compare byte for byte.
//
//   cv_stress <srw|srw_shared|cs|std>  many waiters; the notifier holds the lock across 100 ms points;
//                                      notify_one (token hand-off) and notify_all (generation barrier)
//   cv_semantics                       return values and last errors of the condition-variable functions
//   held_fls <srw|mutex|cs> <exit|exitprocess|ret>
//                                      a worker holds a lock and sleeps; the main thread ends the process; the
//                                      main thread's FLS callback then acquires that lock (orphaned at exit)
//   vprot                              VirtualAlloc / VirtualProtect with executable protections
//   tp_persist                         thread-pool work items and a nested chain of blocking work items
//   ads                                "name::$DATA" (the default data stream) through CreateFile, GetFileAttributes and
//                                      FindFirstFile; the files are prepared by the test

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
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

void join_all(std::vector<HANDLE>& hs) {
    for (HANDLE h : hs) {
        if (WaitForSingleObject(h, 30000) != WAIT_OBJECT_0) {
            say("a thread did not finish within 30 s (lost wake-up)");
            ExitProcess(9);
        }
        CloseHandle(h);
    }
    hs.clear();
}

// ---- condition variables ---------------------------------------------------------------------------------------

// The lock under test, behind one interface: lock, unlock, wait (with the lock held), wake one / all.
struct CvKit {
    enum Kind { Srw, SrwShared, Cs, Std } kind;
    SRWLOCK srw = SRWLOCK_INIT;
    CRITICAL_SECTION cs{};
    CONDITION_VARIABLE cv = CONDITION_VARIABLE_INIT;
    std::mutex m;
    std::condition_variable scv;
    std::unique_lock<std::mutex>* held = nullptr;  // Std: the waiter's lock (one per thread, passed in)

    explicit CvKit(Kind k) : kind(k) { InitializeCriticalSection(&cs); }
    // The writer side is always exclusive.
    void lock_x() {
        if (kind == Cs) EnterCriticalSection(&cs);
        else if (kind == Std) m.lock();
        else AcquireSRWLockExclusive(&srw);
    }
    void unlock_x() {
        if (kind == Cs) LeaveCriticalSection(&cs);
        else if (kind == Std) m.unlock();
        else ReleaseSRWLockExclusive(&srw);
    }
    // Waiters: shared for SrwShared (the predicate is read only), exclusive otherwise. Returns with the lock held.
    template <typename Pred>
    void wait_until(Pred pred) {
        if (kind == Std) {
            std::unique_lock lk(m);
            scv.wait(lk, pred);
            lk.release();  // keep it held; unlock_w releases
            return;
        }
        if (kind == SrwShared) AcquireSRWLockShared(&srw);
        else lock_x();
        while (!pred()) {
            if (kind == Cs) (void)SleepConditionVariableCS(&cv, &cs, INFINITE);
            else if (kind == SrwShared) (void)SleepConditionVariableSRW(&cv, &srw, INFINITE, CONDITION_VARIABLE_LOCKMODE_SHARED);
            else (void)SleepConditionVariableSRW(&cv, &srw, INFINITE, 0);
        }
    }
    void unlock_w() {
        if (kind == SrwShared) ReleaseSRWLockShared(&srw);
        else unlock_x();
    }
    void wake_one() {
        if (kind == Std) scv.notify_one();
        else WakeConditionVariable(&cv);
    }
    void wake_all() {
        if (kind == Std) scv.notify_all();
        else WakeAllConditionVariable(&cv);
    }
};

int cv_stress(const std::string& which) {
    CvKit::Kind k = CvKit::Srw;
    if (which == "srw_shared") k = CvKit::SrwShared;
    else if (which == "cs") k = CvKit::Cs;
    else if (which == "std") k = CvKit::Std;
    else if (which != "srw") return 2;
    CvKit kit(k);

    // Phase 0: one waiter; the notifier takes the lock 80 ms after the wait began and holds it 60 ms, across the
    // waiter's 100 ms point, then wakes it (the V3-B reproducer's timeline), for notify_one and notify_all.
    for (int round = 0; round < 2; ++round) {
        bool flag = false;
        HANDLE w = start([&] {
            kit.wait_until([&] { return flag; });
            kit.unlock_w();
        });
        Sleep(80);
        kit.lock_x();
        Sleep(60);
        flag = true;
        if (round == 0) kit.wake_one();
        else kit.wake_all();
        kit.unlock_x();
        const DWORD r = WaitForSingleObject(w, 2000);
        sayf("single waiter, %s: %s", round == 0 ? "notify_one" : "notify_all",
             r == WAIT_OBJECT_0 ? "woken" : "STILL WAITING after 2 s (lost wake-up)");
        if (r != WAIT_OBJECT_0) {
            kit.lock_x();
            kit.wake_all();  // release it for the next phase
            kit.unlock_x();
        }
        (void)WaitForSingleObject(w, INFINITE);
        CloseHandle(w);
    }

    // Phase 1 (not for shared waiters, which cannot consume): token hand-off with notify_one. Eight consumers;
    // the producer posts one token per notify, every fourth time holding the lock across a 100 ms point.
    constexpr int kConsumers = 8;
    constexpr int kTokens = 64;
    if (k != CvKit::SrwShared) {
        int tokens = 0;
        int consumed = 0;
        bool done = false;
        std::vector<HANDLE> hs;
        for (int i = 0; i < kConsumers; ++i) {
            hs.push_back(start([&] {
                for (;;) {
                    kit.wait_until([&] { return tokens > 0 || done; });
                    if (tokens > 0) {
                        --tokens;
                        ++consumed;
                        kit.unlock_w();
                        continue;
                    }
                    kit.unlock_w();
                    break;
                }
            }));
        }
        Sleep(50);
        auto consumed_now = [&] {
            kit.lock_x();
            const int c = consumed;
            kit.unlock_x();
            return c;
        };
        for (int t = 0; t < kTokens; ++t) {
            const bool held = t % 16 == 0;
            if (held) {
                // Every consumer is back in its wait; this wake must reach one of them although each passes
                // its 100 ms point while the lock is held. No later wake may mask a lost one.
                for (int spin = 0; spin < 400 && consumed_now() != t; ++spin) Sleep(5);
                Sleep(30);
            }
            kit.lock_x();
            if (held) Sleep(130);
            ++tokens;
            kit.wake_one();
            if (held) Sleep(30);
            kit.unlock_x();
            if (held) {
                int spin = 0;
                for (; spin < 400 && consumed_now() != t + 1; ++spin) Sleep(5);
                if (spin == 400) sayf("token %d not consumed within 2 s (lost wake-up)", t);
            } else if (t % 8 == 0) {
                Sleep(5);
            }
        }
        // Every token must be consumed by the waiters before `done`.
        for (int spin = 0; spin < 3000; ++spin) {
            kit.lock_x();
            const bool all = consumed == kTokens;
            kit.unlock_x();
            if (all) break;
            Sleep(10);
        }
        kit.lock_x();
        sayf("notify_one: tokens posted=%d consumed=%d", kTokens, consumed);
        done = true;
        kit.wake_all();
        kit.unlock_x();
        join_all(hs);
        say("notify_one: every consumer ended");
    }

    // Phase 2: generation barrier with notify_all. Eight waiters wait for each new generation; the notifier holds
    // the lock across a 100 ms point before every second broadcast.
    constexpr int kGenerations = 6;
    int gen = 0;
    int seen_total = 0;
    LONG seen_atomic = 0;
    std::vector<HANDLE> hs;
    for (int i = 0; i < kConsumers; ++i) {
        hs.push_back(start([&] {
            int mine = 0;
            for (;;) {
                const int want = mine + 1;
                kit.wait_until([&] { return gen >= want; });
                mine = gen;
                kit.unlock_w();
                InterlockedIncrement(&seen_atomic);
                if (mine >= kGenerations) break;
            }
        }));
    }
    for (int g = 1; g <= kGenerations; ++g) {
        Sleep(30);  // let them queue
        kit.lock_x();
        if (g % 2 == 1) Sleep(130);
        gen = g;
        kit.wake_all();
        kit.unlock_x();
        // Every waiter observes this generation before the next broadcast (which would mask a lost wake).
        int spin = 0;
        for (; spin < 400 && InterlockedCompareExchange(&seen_atomic, 0, 0) < kConsumers * g; ++spin) Sleep(5);
        if (spin == 400) sayf("generation %d not seen by every waiter within 2 s (lost wake-up)", g);
    }
    join_all(hs);
    seen_total = static_cast<int>(seen_atomic);
    sayf("notify_all: generations=%d every waiter saw the last one=%d", kGenerations,
         seen_total >= kConsumers ? 1 : 0);
    return 0;
}

int cv_semantics() {
    CRITICAL_SECTION cs;
    InitializeCriticalSection(&cs);
    CONDITION_VARIABLE cv;
    InitializeConditionVariable(&cv);
    SRWLOCK srw = SRWLOCK_INIT;
    // Recursive critical section: one level is released (another thread cannot enter), the wake still arrives.
    EnterCriticalSection(&cs);
    EnterCriticalSection(&cs);
    static int other_try = -1;
    HANDLE h = start([&] {
        other_try = TryEnterCriticalSection(&cs);
        if (other_try) LeaveCriticalSection(&cs);
        Sleep(50);
        WakeConditionVariable(&cv);
    });
    SetLastError(1234);
    BOOL r = SleepConditionVariableCS(&cv, &cs, 5000);
    sayf("recursive cs: r=%d err=%lu other TryEnter=%d recursion=%ld", r, GetLastError(), other_try, cs.RecursionCount);
    WaitForSingleObject(h, INFINITE);
    CloseHandle(h);
    LeaveCriticalSection(&cs);
    LeaveCriticalSection(&cs);
    // Timeouts.
    EnterCriticalSection(&cs);
    SetLastError(0);
    r = SleepConditionVariableCS(&cv, &cs, 0);
    sayf("cs timeout 0: r=%d err=%lu", r, GetLastError());
    const ULONGLONG t0 = GetTickCount64();
    r = SleepConditionVariableCS(&cv, &cs, 250);
    const ULONGLONG dt = GetTickCount64() - t0;
    sayf("cs timeout 250: r=%d err=%lu waited>=235ms=%d", r, GetLastError(), dt >= 235 ? 1 : 0);
    const BOOL held = TryEnterCriticalSection(&cs);
    sayf("cs held after the timeout (recursive TryEnter)=%d", held);
    if (held) LeaveCriticalSection(&cs);
    LeaveCriticalSection(&cs);
    AcquireSRWLockExclusive(&srw);
    SetLastError(0);
    r = SleepConditionVariableSRW(&cv, &srw, 10, 2);
    sayf("srw bad flags: r=%d err=%lu", r, GetLastError());
    r = SleepConditionVariableSRW(&cv, &srw, 130, 0);
    sayf("srw timeout 130: r=%d err=%lu", r, GetLastError());
    sayf("srw held after the timeout (TryAcquire from this thread)=%d", TryAcquireSRWLockExclusive(&srw));
    ReleaseSRWLockExclusive(&srw);
    AcquireSRWLockShared(&srw);
    r = SleepConditionVariableSRW(&cv, &srw, 30, CONDITION_VARIABLE_LOCKMODE_SHARED);
    sayf("srw shared timeout 30: r=%d err=%lu", r, GetLastError());
    sayf("shared held after the timeout (TryAcquireShared)=%d", TryAcquireSRWLockShared(&srw));
    ReleaseSRWLockShared(&srw);
    ReleaseSRWLockShared(&srw);
    // A wake with nobody waiting is not remembered.
    WakeConditionVariable(&cv);
    WakeAllConditionVariable(&cv);
    AcquireSRWLockExclusive(&srw);
    r = SleepConditionVariableSRW(&cv, &srw, 50, 0);
    sayf("earlier wake not remembered: r=%d err=%lu", r, GetLastError());
    ReleaseSRWLockExclusive(&srw);
    // A successful wait leaves the last error as it was.
    AcquireSRWLockExclusive(&srw);
    h = start([&] {
        Sleep(30);
        AcquireSRWLockExclusive(&srw);
        WakeConditionVariable(&cv);
        ReleaseSRWLockExclusive(&srw);
    });
    SetLastError(4321);
    r = SleepConditionVariableSRW(&cv, &srw, 10000, 0);
    sayf("woken: r=%d err=%lu", r, GetLastError());
    ReleaseSRWLockExclusive(&srw);
    WaitForSingleObject(h, INFINITE);
    CloseHandle(h);
    return 0;
}

// ---- a lock orphaned by a worker the exit killed ----------------------------------------------------------------

SRWLOCK g_srw = SRWLOCK_INIT;
std::mutex g_mutex;
CRITICAL_SECTION g_cs;
int g_lock_kind = 0;  // 0 srw, 1 mutex, 2 cs

void acquire_kind() {
    if (g_lock_kind == 0) AcquireSRWLockExclusive(&g_srw);
    else if (g_lock_kind == 1) g_mutex.lock();
    else EnterCriticalSection(&g_cs);
}

void WINAPI fls_cb(PVOID) {
    say("fls callback acquires the lock");
    acquire_kind();
    say("fls callback holds the lock (natively unreachable)");
}

int held_fls(const std::string& lock, const std::string& how) {
    g_lock_kind = lock == "srw" ? 0 : lock == "mutex" ? 1 : 2;
    InitializeCriticalSection(&g_cs);
    const DWORD idx = FlsAlloc(&fls_cb);
    (void)FlsSetValue(idx, reinterpret_cast<PVOID>(1));
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    CloseHandle(start([ready] {
        acquire_kind();
        say("worker holds the lock and sleeps");
        SetEvent(ready);
        Sleep(INFINITE);
    }));
    WaitForSingleObject(ready, INFINITE);
    if (how == "exitprocess") {
        say("main calls ExitProcess(41)");
        ExitProcess(41);
    }
    if (how == "exit") {
        say("main calls exit(42)");
        std::exit(42);
    }
    say("main returns 43");
    return 43;
}

// ---- thread-pool work on persistent workers ------------------------------------------------------------------

struct TlNoisy {
    int touched = 0;
    // Only a thread that used it reports (pool threads); see the X3 report for the main thread's untouched instance.
    ~TlNoisy() {
        if (touched != 0) say("thread_local dtor on a pool thread (natively never: pool threads are killed at exit)");
    }
};
thread_local TlNoisy t_noisy;

// Resolved at run time: the default runtime mode rejects static thread-pool imports at load.
struct TpApi {
    PTP_WORK(WINAPI* create)(PTP_WORK_CALLBACK, PVOID, PTP_CALLBACK_ENVIRON){nullptr};
    VOID(WINAPI* submit)(PTP_WORK){nullptr};
    VOID(WINAPI* wait)(PTP_WORK, BOOL){nullptr};
    VOID(WINAPI* close)(PTP_WORK){nullptr};
};
TpApi g_tp;

struct Chain {
    PTP_WORK self{nullptr};
    int depth{0};
    HANDLE done{nullptr};
};

void CALLBACK chain_cb(PTP_CALLBACK_INSTANCE, PVOID ctx, PTP_WORK) {
    auto* c = static_cast<Chain*>(ctx);
    t_noisy.touched++;
    if (c->depth > 0) {
        // Blocks on a task submitted from inside a task: the pool must not starve.
        Chain inner{nullptr, c->depth - 1, CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        inner.self = g_tp.create(&chain_cb, &inner, nullptr);
        g_tp.submit(inner.self);
        (void)WaitForSingleObject(inner.done, INFINITE);
        g_tp.wait(inner.self, FALSE);
        g_tp.close(inner.self);
        CloseHandle(inner.done);
    }
    SetEvent(c->done);
}

LONG g_plain_runs = 0;
void CALLBACK plain_cb(PTP_CALLBACK_INSTANCE, PVOID, PTP_WORK) {
    t_noisy.touched++;
    InterlockedIncrement(&g_plain_runs);
}

int tp_persist() {
    const HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    g_tp.create = reinterpret_cast<decltype(g_tp.create)>(reinterpret_cast<void*>(GetProcAddress(k32, "CreateThreadpoolWork")));
    g_tp.submit = reinterpret_cast<decltype(g_tp.submit)>(reinterpret_cast<void*>(GetProcAddress(k32, "SubmitThreadpoolWork")));
    g_tp.wait = reinterpret_cast<decltype(g_tp.wait)>(reinterpret_cast<void*>(GetProcAddress(k32, "WaitForThreadpoolWorkCallbacks")));
    g_tp.close = reinterpret_cast<decltype(g_tp.close)>(reinterpret_cast<void*>(GetProcAddress(k32, "CloseThreadpoolWork")));
    if (g_tp.create == nullptr || g_tp.submit == nullptr || g_tp.wait == nullptr || g_tp.close == nullptr) {
        say("thread-pool functions not available");
        return 3;
    }
    PTP_WORK w = g_tp.create(&plain_cb, nullptr, nullptr);
    for (int i = 0; i < 20; ++i) g_tp.submit(w);
    g_tp.wait(w, FALSE);
    g_tp.close(w);
    sayf("plain work items run=%ld", g_plain_runs);
    Chain outer{nullptr, 12, CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    outer.self = g_tp.create(&chain_cb, &outer, nullptr);
    g_tp.submit(outer.self);
    sayf("nested chain of 13 blocking tasks finished=%d", WaitForSingleObject(outer.done, 20000) == WAIT_OBJECT_0 ? 1 : 0);
    g_tp.wait(outer.self, FALSE);
    g_tp.close(outer.self);
    Sleep(50);  // natively idle pool threads stay alive this long
    say("main returns");
    return 0;
}

// ---- executable protections on allocated memory --------------------------------------------------------------

int vprot() {
    // Resolved at run time: the default runtime mode rejects a static VirtualProtect import at load.
    const HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    const auto VirtualProtect = reinterpret_cast<BOOL(WINAPI*)(LPVOID, SIZE_T, DWORD, PDWORD)>(
        reinterpret_cast<void*>(GetProcAddress(k32, "VirtualProtect")));
    const auto VirtualAlloc = reinterpret_cast<LPVOID(WINAPI*)(LPVOID, SIZE_T, DWORD, DWORD)>(
        reinterpret_cast<void*>(GetProcAddress(k32, "VirtualAlloc")));
    const auto VirtualFree = reinterpret_cast<BOOL(WINAPI*)(LPVOID, SIZE_T, DWORD)>(
        reinterpret_cast<void*>(GetProcAddress(k32, "VirtualFree")));
    const auto VirtualQuery = reinterpret_cast<SIZE_T(WINAPI*)(LPCVOID, PMEMORY_BASIC_INFORMATION, SIZE_T)>(
        reinterpret_cast<void*>(GetProcAddress(k32, "VirtualQuery")));
    if (VirtualProtect == nullptr || VirtualAlloc == nullptr || VirtualFree == nullptr || VirtualQuery == nullptr) {
        say("VirtualProtect not available");
        return 3;
    }
    void* p = VirtualAlloc(nullptr, 65536, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    sayf("alloc rw ok=%d", p != nullptr ? 1 : 0);
    for (const DWORD prot : {static_cast<DWORD>(PAGE_EXECUTE), static_cast<DWORD>(PAGE_EXECUTE_READ),
                             static_cast<DWORD>(PAGE_EXECUTE_READWRITE), static_cast<DWORD>(PAGE_EXECUTE_WRITECOPY)}) {
        DWORD old = 0;
        SetLastError(0);
        const BOOL r = VirtualProtect(p, 4096, prot, &old);
        sayf("protect 0x%02lX r=%d err=%lu", prot, r, r ? 0ul : GetLastError());
        SetLastError(0);
        void* q = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, prot);
        sayf("alloc 0x%02lX ok=%d err=%lu", prot, q != nullptr ? 1 : 0, q != nullptr ? 0ul : GetLastError());
        if (q != nullptr) VirtualFree(q, 0, MEM_RELEASE);
    }
    DWORD old = 0;
    const BOOL r = VirtualProtect(p, 4096, PAGE_READONLY, &old);
    sayf("protect readonly r=%d old=0x%02lX", r, old);
    MEMORY_BASIC_INFORMATION mbi{};
    (void)VirtualQuery(p, &mbi, sizeof(mbi));
    sayf("query protect=0x%02lX", mbi.Protect);
    VirtualFree(p, 0, MEM_RELEASE);
    return 0;
}

// ---- the default data stream ("name::$DATA") -------------------------------------------------------------------

void ads_probe(const wchar_t* name) {
    HANDLE h = CreateFileW(name, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    const DWORD e1 = h == INVALID_HANDLE_VALUE ? GetLastError() : 0;
    char buf[32] = {};
    DWORD n = 0;
    if (h != INVALID_HANDLE_VALUE) {
        (void)ReadFile(h, buf, sizeof(buf) - 1, &n, nullptr);
        CloseHandle(h);
    }
    const DWORD a = GetFileAttributesW(name);
    const DWORD e2 = a == INVALID_FILE_ATTRIBUTES ? GetLastError() : 0;
    WIN32_FILE_ATTRIBUTE_DATA ad{};
    const BOOL x = GetFileAttributesExW(name, GetFileExInfoStandard, &ad);
    const DWORD e3 = x ? 0 : GetLastError();
    WIN32_FIND_DATAW fd{};
    HANDLE f = FindFirstFileW(name, &fd);
    const DWORD e4 = f == INVALID_HANDLE_VALUE ? GetLastError() : 0;
    if (f != INVALID_HANDLE_VALUE) FindClose(f);
    char nm[160] = {};
    (void)WideCharToMultiByte(CP_UTF8, 0, name, -1, nm, sizeof(nm), nullptr, nullptr);
    sayf("[%s] open=%d e=%lu data=%s attr=%d e=%lu dir=%d attrex=%d e=%lu size=%lu find=%d e=%lu", nm,
         h != INVALID_HANDLE_VALUE ? 1 : 0, e1, buf, a != INVALID_FILE_ATTRIBUTES ? 1 : 0, e2,
         a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0 ? 1 : 0, x ? 1 : 0, e3,
         x ? ad.nFileSizeLow : 0ul, f != INVALID_HANDLE_VALUE ? 1 : 0, e4);
}

int ads() {
    for (const wchar_t* n : {L"x3_ads.txt::$DATA", L"x3_ads.txt::$data", L"X3_ADS.TXT::$Data", L"x3_ads.txt::$DATA.",
                             L"x3_ads.txt::$DATA ", L"x3_ads.txt.::$DATA", L"x3_ads.txt ::$DATA",
                             L"x3_adsdir\\x3_in.txt::$DATA", L"x3_adsdir\\..\\x3_ads.txt::$DATA",
                             L".\\x3_ads.txt::$DATA", L"x3_adsdir::$DATA", L"x3_missing.txt::$DATA"}) {
        ads_probe(n);
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    const std::string m = argc > 1 ? argv[1] : "";
    const std::string a1 = argc > 2 ? argv[2] : "";
    const std::string a2 = argc > 3 ? argv[3] : "";
    if (m == "cv_stress") return cv_stress(a1);
    if (m == "cv_semantics") return cv_semantics();
    if (m == "held_fls") return held_fls(a1, a2);
    if (m == "vprot") return vprot();
    if (m == "tp_persist") return tp_persist();
    if (m == "ads") return ads();
    if (m == "ok") {
        say("ok");
        return 0;
    }
    return 2;
}
