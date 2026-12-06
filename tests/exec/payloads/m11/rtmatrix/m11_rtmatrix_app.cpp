// SPDX-License-Identifier: GPL-3.0-or-later
// Runtime conformance matrix guest (package R5). A stock /MD console program: argv[1] names one case and each
// case exercises one corner of the Microsoft C/C++ runtime that a guest can reach (exit paths, threads,
// heap provenance, locale, stdio and descriptors, invalid parameters).
//
// The same EXE is run natively and as a guest of the runtime in private-runtime mode; the tests in
// tests/m11/m11_rtmatrix_tests.cpp compare the two. Several cases end the process abnormally on purpose
// (fast-fail, access violation, heap corruption, hang). Relative file names refer to the working
// directory (natively) or the package root (as a guest); both hold a copy of this EXE.
#include <windows.h>
#include <direct.h>
#include <fcntl.h>
#include <float.h>
#include <io.h>
#include <locale.h>
#include <process.h>
#include <share.h>
#include <sys/stat.h>
#include <atomic>
#include <cfenv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <future>
#include <iomanip>
#include <iostream>
#include <locale>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

// Name of this EXE inside the working directory / package root.
static const char* const kSelf = "m11_rtmatrix_app.exe";

static std::string g_mode;
static void say(const char* s) {
    std::printf("%s\n", s);
    std::fflush(stdout);
}

// ---- static initialization exit -----------------------------------------------------------------
static int sinit_probe() {
    if (__argc > 1 && std::strcmp(__argv[1], "sinit_exit") == 0) {
        std::printf("static init calls exit(9)\n");
        std::fflush(stdout);
        std::exit(9);
    }
    return 1;
}
static int g_sinit = sinit_probe();

// ---- exit-phase helpers -----------------------------------------------------------------------------
static void h_print1() { say("atexit h1 (registered first, runs last)"); }
static void h_nested_exit() {
    say("atexit h2 calls exit(5)");
    std::exit(5);
}
static void h_print3() { say("atexit h3 (registered last, runs first)"); }
static void h_block() {
    say("atexit handler blocks forever");
    for (;;) Sleep(1000);
}
static void h_spawn_thread() {
    say("atexit handler creates a thread");
    std::thread t([] { say("thread created in atexit handler ran"); });
    t.join();
    say("atexit handler joined it");
}
struct TlDtor {
    const char* name;
    ~TlDtor() {
        std::printf("thread_local dtor %s\n", name);
        std::fflush(stdout);
        if (g_mode == "tl_fault") {
            volatile int* p = nullptr;
            *p = 1;
        }
    }
};
static thread_local TlDtor t_obj{"main"};
struct StaticDtor {
    ~StaticDtor() { say("static dtor runs"); }
} g_static_dtor;

static std::mutex g_m;
static std::condition_variable g_cv;
static bool g_flag = false;

static void worker_exit_after(int ms, int how, int code) {
    std::thread([=] {
        Sleep(ms);
        std::printf("worker ends process (how=%d code=%d)\n", how, code);
        std::fflush(stdout);
        if (how == 0) std::exit(code);
        if (how == 1) ExitProcess(static_cast<UINT>(code));
        if (how == 2) std::quick_exit(code);
        if (how == 3) TerminateProcess(GetCurrentProcess(), static_cast<UINT>(code));
    }).detach();
}

static void seh_probe() {
    __try {
        RaiseException(0xE0001234, 0, 0, nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        std::puts("caught SEH");
    }
}

static int run_mode(const std::string& m, int argc, char** argv) {
    // ======================= exit phase =========================================================
    if (m == "nested_exit") {
        std::atexit(h_print1);
        std::atexit(h_nested_exit);
        std::atexit(h_print3);
        say("main returns 0");
        return 0;
    }
    if (m == "quick_exit") {
        std::at_quick_exit(h_print1);
        std::atexit(h_print3);
        say("main calls quick_exit(4)");
        std::quick_exit(4);
    }
    if (m == "_Exit") {
        std::atexit(h_print1);
        std::printf("buffered-not-flushed");
        _Exit(6);
    }
    if (m == "_exit") {
        std::atexit(h_print1);
        say("main calls _exit(7)");
        _exit(7);
    }
    if (m == "abort") {
        say("main calls abort");
        std::abort();
    }
    if (m == "terminate") {
        say("main calls std::terminate");
        std::terminate();
    }
    if (m == "throw_main") {
        say("main throws");
        throw std::runtime_error("uncaught on main");
    }
    if (m == "throw_worker") {
        std::thread t([] {
            say("worker throws");
            throw std::runtime_error("uncaught on worker");
        });
        t.join();
        say("main after join (should not print)");
        return 0;
    }
    if (m == "terminate_process") {
        std::atexit(h_print1);
        say("TerminateProcess(self, 11)");
        TerminateProcess(GetCurrentProcess(), 11);
        say("after TerminateProcess (should not print)");
        return 0;
    }
    if (m == "exitthread_main") {
        std::atexit(h_print1);
        say("ExitThread(12) on main");
        ExitThread(12);
    }
    if (m == "exitthread_worker") {
        HANDLE h = CreateThread(nullptr, 0, [](LPVOID) -> DWORD { ExitThread(13); }, nullptr, 0, nullptr);
        WaitForSingleObject(h, INFINITE);
        DWORD c = 0;
        GetExitCodeThread(h, &c);
        std::printf("worker ExitThread code %lu\n", c);
        CloseHandle(h);
        return 0;
    }
    if (m == "endthreadex_worker") {
        unsigned tid = 0;
        auto h = reinterpret_cast<HANDLE>(_beginthreadex(nullptr, 0, [](void*) -> unsigned { _endthreadex(14); return 0; }, nullptr, 0, &tid));
        WaitForSingleObject(h, INFINITE);
        DWORD c = 0;
        GetExitCodeThread(h, &c);
        std::printf("worker _endthreadex code %lu\n", c);
        CloseHandle(h);
        return 0;
    }
    if (m == "atexit_block") {
        std::atexit(h_block);
        say("main returns 0");
        return 0;
    }
    if (m == "atexit_thread") {
        std::atexit(h_spawn_thread);
        say("main returns 0");
        return 0;
    }
    if (m == "tl_order" || m == "tl_fault") {
        (void)t_obj.name;  // force construction
        std::atexit(h_print1);
        say("main returns 0");
        return 0;
    }
    if (m == "tl_worker") {
        (void)t_obj.name;
        std::printf("main tid touched t_obj\n");
        std::thread t([] { say("worker runs without touching t_obj"); });
        t.join();
        say("main returns 0");
        return 0;
    }
    if (m == "main_cv_worker_exit" || m == "main_cv_worker_exitprocess") {
        worker_exit_after(200, m == "main_cv_worker_exit" ? 0 : 1, 21);
        std::unique_lock lk(g_m);
        g_cv.wait(lk, [] { return g_flag; });
        say("main woke (should not print)");
        return 0;
    }
    if (m == "main_mutex_worker_exit") {
        // Deliberately leaked: the mutex stays locked by a thread that never ends.
        std::mutex* never = std::make_unique<std::mutex>().release();
        std::thread([never] { never->lock(); Sleep(INFINITE); }).detach();
        Sleep(50);
        worker_exit_after(200, 0, 22);
        never->lock();
        return 0;
    }
    if (m == "main_sleep_worker_exit") {
        worker_exit_after(200, 0, 23);
        Sleep(INFINITE);
        return 0;
    }
    if (m == "main_wfso_worker_exit") {
        HANDLE e = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        worker_exit_after(200, 0, 24);
        WaitForSingleObject(e, INFINITE);
        return 0;
    }
    if (m == "main_join_worker_exit") {
        worker_exit_after(200, 0, 25);
        std::thread t([] { Sleep(INFINITE); });
        t.join();
        return 0;
    }
    if (m == "main_spin_worker_exit") {
        worker_exit_after(200, 0, 26);
        volatile unsigned long long x = 0;
        for (;;) x = x + 1;
    }
    if (m == "spin_worker") {
        std::thread([] {
            volatile unsigned long long x = 0;
            for (;;) x = x + 1;
        }).detach();
        Sleep(50);
        say("main returns 0 with a spinning worker");
        return 0;
    }
    if (m == "late_print_worker") {
        std::thread([] {
            const auto end = GetTickCount64() + 6000;
            volatile unsigned long long x = 0;
            while (GetTickCount64() < end) x = x + 1;  // busy: not a cancellation point
            std::printf("late worker prints after the guest was torn down\n");
            std::fflush(stdout);
        }).detach();
        Sleep(50);
        say("main returns 0 with a busy worker that prints in 6 s");
        return 0;
    }
    if (m == "late_free_worker") {
        char* p = _strdup("x");
        std::thread([p] {
            const auto end = GetTickCount64() + 6000;
            volatile unsigned long long x = 0;
            while (GetTickCount64() < end) x = x + 1;
            void* q = std::malloc(16);
            std::free(q);
            std::free(p);
        }).detach();
        Sleep(50);
        say("main returns 0 with a busy worker that uses the heap in 6 s");
        return 0;
    }
    if (m == "print_worker") {
        std::thread([] {
            for (unsigned long long i = 0;; ++i) {
                if (i % 50000000ULL == 0) {
                    std::printf("stray worker still alive %llu\n", i);
                    std::fflush(stdout);
                }
            }
        }).detach();
        Sleep(50);
        say("main returns 0 with a looping worker");
        return 0;
    }
    if (m == "main_getchar_worker_exit") {
        worker_exit_after(300, 0, 27);
        const int c = std::getchar();
        std::printf("getchar returned %d (should not print)\n", c);
        return 0;
    }
    // ======================= threads =========================================================
    if (m == "beginthread_sizes") {
        const unsigned long long sizes[] = {0ull, 64ull << 10, 1ull << 30, (1ull << 30) + (64ull << 10), 2ull << 30, 0xFFFFFFFFull};
        for (auto s : sizes) {
            unsigned tid = 0;
            errno = 0;
            const auto h = _beginthreadex(nullptr, static_cast<unsigned>(s), [](void*) -> unsigned { return 7; }, nullptr,
                                          STACK_SIZE_PARAM_IS_A_RESERVATION, &tid);
            const int e = errno;
            const DWORD le = GetLastError();
            DWORD code = 0;
            if (h) {
                WaitForSingleObject(reinterpret_cast<HANDLE>(h), INFINITE);
                GetExitCodeThread(reinterpret_cast<HANDLE>(h), &code);
                CloseHandle(reinterpret_cast<HANDLE>(h));
            }
            std::printf("_beginthreadex reserve=0x%llx -> %s errno=%d lasterr=%lu code=%lu\n", s, h ? "ok" : "FAILED", h ? 0 : e,
                        h ? 0ul : le, code);
        }
        for (auto s : sizes) {
            HANDLE h = CreateThread(nullptr, static_cast<SIZE_T>(s), [](LPVOID) -> DWORD { return 8; }, nullptr, 0, nullptr);
            const DWORD le = GetLastError();
            DWORD code = 0;
            if (h) {
                WaitForSingleObject(h, INFINITE);
                GetExitCodeThread(h, &code);
                CloseHandle(h);
            }
            std::printf("CreateThread commit=0x%llx -> %s lasterr=%lu code=%lu\n", s, h ? "ok" : "FAILED", h ? 0ul : le, code);
        }
        return 0;
    }
    if (m == "many_threads") {
        std::vector<std::thread> v;
        for (int i = 0; i < 200; ++i) v.emplace_back([] { Sleep(10); });
        for (auto& t : v) t.join();
        for (int i = 0; i < 50; ++i) std::thread([] {}).detach();
        Sleep(100);
        say("many_threads done");
        return 0;
    }
    // ======================= heap provenance ==============================================================
    if (m == "free_interior") {
        char* p = static_cast<char*>(std::malloc(64));
        say("free(interior)");
        std::free(p + 8);
        say("returned (natively undefined)");
        return 0;
    }
    if (m == "free_stack") {
        char buf[32];
        say("free(stack)");
        std::free(buf);
        say("returned");
        return 0;
    }
    if (m == "free_processheap") {
        void* p = HeapAlloc(GetProcessHeap(), 0, 64);
        say("free(HeapAlloc(GetProcessHeap()))");
        std::free(p);
        say("returned (natively OK: CRT heap is the process heap)");
        return 0;
    }
    if (m == "free_virtualalloc") {
        void* p = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        say("free(VirtualAlloc)");
        std::free(p);
        say("returned");
        return 0;
    }
    if (m == "realloc_interior") {
        char* p = static_cast<char*>(std::malloc(64));
        say("realloc(interior)");
        void* q = std::realloc(p + 16, 128);
        std::printf("returned %p\n", q);
        return 0;
    }
    if (m == "msize_stack") {
        char buf[32];
        say("_msize(stack)");
        std::printf("%zu\n", _msize(buf));
        return 0;
    }
    if (m == "aligned_free_malloc") {
        void* p = std::malloc(64);
        say("_aligned_free(malloc block)");
        _aligned_free(p);
        say("returned");
        return 0;
    }
    if (m == "free_runtime_alloc") {
        char* a = _strdup("x");
        std::free(a);
        char* b = _getcwd(nullptr, 0);
        std::printf("cwd=%s\n", b);
        std::free(b);
        char* c = _fullpath(nullptr, "a\\b.txt", 0);
        std::printf("fullpath=%s\n", c ? c : "(null)");
        std::free(c);
        wchar_t* w = _wgetcwd(nullptr, 0);
        std::free(w);
        char* d = nullptr;
        size_t dl = 0;
        _dupenv_s(&d, &dl, "PZV_GUEST_ENV");
        std::free(d);
        wchar_t* wd = _wcsdup(L"wide");
        std::free(wd);
        char* tn = _tempnam(nullptr, "pz");
        std::printf("_tempnam=%s\n", tn ? tn : "(null)");
        std::free(tn);
        std::string s = std::to_string(3.25);
        std::printf("to_string=%s\n", s.c_str());
        std::printf("typeid=%s\n", typeid(std::runtime_error).name());
        try {
            throw std::runtime_error("what-text");
        } catch (const std::exception& e) {
            std::printf("caught %s\n", e.what());
        }
        say("free_runtime_alloc done");
        return 0;
    }
    if (m == "delete_mismatch") {
        // Deliberate allocation/deallocation mismatch: the probe itself.
        int* p = new int[4];
        say("delete (scalar) on new[]");
        delete p;
        say("returned");
        return 0;
    }
    if (m == "mt_heap_exit") {
        for (int t = 0; t < 4; ++t) {
            std::thread([] {
                std::vector<void*> v;
                for (unsigned i = 0;; ++i) {
                    v.push_back(std::malloc(16 + (i % 512)));
                    if (v.size() > 256) {
                        for (void* p : v) std::free(p);
                        v.clear();
                    }
                }
            }).detach();
        }
        Sleep(200);
        say("main exit(31) while 4 threads malloc/free");
        std::exit(31);
    }
    // ======================= locale / msvcp =========================================================
    if (m == "locale_basic") {
        std::locale c("C");
        std::printf("C name=%s\n", c.name().c_str());
        std::locale u("");
        std::printf("user name nonempty=%d\n", (int)!u.name().empty());
        std::ostringstream os;
        os.imbue(u);
        os << 1234.5 << ' ' << 1234567;
        std::printf("user formatted len=%zu\n", os.str().size());
        std::printf("toupper=%c\n", std::use_facet<std::ctype<char>>(u).toupper('a'));
        std::printf("collate cmp=%d\n", std::use_facet<std::collate<char>>(u).compare("a", "a" + 1, "b", "b" + 1));
        std::tm tm{};
        tm.tm_year = 120; tm.tm_mon = 0; tm.tm_mday = 2;
        std::ostringstream ts;
        ts.imbue(u);
        ts << std::put_time(&tm, "%c");
        std::printf("put_time len=%zu\n", ts.str().size());
        std::istringstream is("2020-03-04");
        std::tm t2{};
        is >> std::get_time(&t2, "%Y-%m-%d");
        std::printf("get_time mon=%d\n", t2.tm_mon);
        std::printf("moneypunct curr len=%zu\n", std::use_facet<std::moneypunct<char>>(u).curr_symbol().size());
        say("locale_basic done");
        return 0;
    }
    if (m == "locale_named") {
        const char* name = argc > 2 ? argv[2] : "de-DE";
        try {
            std::locale d(name);
            std::ostringstream os;
            os.imbue(d);
            os << 1234.5;
            std::printf("%s formatted=%s\n", name, os.str().c_str());
            std::cout.imbue(d);
            std::cout << "cout under " << name << ": " << 2.5 << std::endl;
        } catch (const std::exception& e) {
            std::printf("locale(%s) threw %s\n", name, e.what());
        }
        say("locale_named done");
        return 0;
    }
    if (m == "locale_loop") {
        const auto end = GetTickCount64() + 1500;
        unsigned n = 0;
        while (GetTickCount64() < end) {
            std::locale d("de-DE");
            ++n;
        }
        std::printf("constructed %u named locales\n", n > 0 ? 1u : 0u);
        return 0;
    }
    if (m == "locinfo_exit") {
        std::_Locinfo li("de-DE");
        say("inside _Locinfo(\"de-DE\"); calling exit(0)");
        std::exit(0);
    }
    if (m == "locinfo_fault") {
        std::_Locinfo li("de-DE");
        say("inside _Locinfo(\"de-DE\"); null write");
        *static_cast<volatile int*>(nullptr) = 1;
    }
    if (m == "lockfile_exit") {
        _lock_file(stdout);
        std::fputs("stdout locked; calling exit(0)\n", stdout);
        std::fflush(stdout);
        std::exit(0);
    }
    if (m == "lockfile_fault") {
        _lock_file(stdout);
        std::fputs("stdout locked; null write\n", stdout);
        std::fflush(stdout);
        *static_cast<volatile int*>(nullptr) = 1;
    }
    if (m == "printf_badptr") {
        std::fputs("printf(\"%s\", (char*)16)\n", stdout);
        std::fflush(stdout);
        std::printf("%s\n", reinterpret_cast<const char*>(16));
    }
    if (m == "fwrite_badptr") {
        std::fputs("fwrite((char*)16, 1, 8, stdout)\n", stdout);
        std::fflush(stdout);
        std::fwrite(reinterpret_cast<const char*>(16), 1, 8, stdout);
    }
    if (m == "ofstream_exit" || m == "cout_exit") {
        struct NP : std::num_put<char> {
            iter_type do_put(iter_type, std::ios_base&, char, long) const override {
                std::exit(0);
            }
        };
        if (m == "cout_exit") {
            say("cout << 1 with a num_put facet that calls exit(0)");
            std::cout.imbue(std::locale(std::locale::classic(), new NP));
            std::cout << 1L;
        }
        std::ofstream f("of_exit.txt");
        f << "partial";
        f.imbue(std::locale(std::locale::classic(), new NP));
        say("ofstream << 1 with a num_put facet that calls exit(0)");
        f << 1L;
    }
    if (m == "cout_badwrite") {
        say("cout.write((const char*)16, 8)");
        std::cout.write(reinterpret_cast<const char*>(16), 8);
        std::cout.flush();
    }
    if (m == "locale_worker_exit") {
        std::thread([] {
            for (;;) {
                std::locale d("de-DE");
            }
        }).detach();
        Sleep(300);
        say("main exit(0) while a worker constructs named locales");
        std::exit(0);
    }
    if (m == "ntaexit_main") {
        std::unique_lock lk(g_m);
        std::notify_all_at_thread_exit(g_cv, std::move(lk));
        std::printf("main tid=%lu registered notify_all_at_thread_exit\n", GetCurrentThreadId());
        return 0;
    }
    if (m == "ntaexit_worker_exitthread") {
        unsigned tid = 0;
        auto h = reinterpret_cast<HANDLE>(_beginthreadex(nullptr, 0, [](void*) -> unsigned {
            std::unique_lock lk(g_m);
            std::notify_all_at_thread_exit(g_cv, std::move(lk));
            std::printf("worker tid=%lu registered; _endthreadex\n", GetCurrentThreadId());
            std::fflush(stdout);
            _endthreadex(0);
            return 0;
        }, nullptr, 0, &tid));
        WaitForSingleObject(h, INFINITE);
        CloseHandle(h);
        say("main returns");
        return 0;
    }
    // ---- W2A-11 reproducers: wide console output and std::async (rejected at load in the shared runtime) ----
    if (m == "wcout_basic") {
        std::wcout << L"wide cout " << 42 << L' ' << 1.5 << std::endl;
        std::wcerr << L"wide cerr" << std::endl;
        return 0;
    }
    if (m == "async_deferred") {
        auto f = std::async(std::launch::deferred, [] { return 7; });
        std::printf("deferred get=%d\n", f.get());
        return 0;
    }
    if (m == "async_launch") {
        auto f = std::async(std::launch::async, [] { return 8; });
        std::printf("async get=%d\n", f.get());
        std::printf("async void ok=%d\n", (std::async(std::launch::async, [] {}).wait(), 1));
        return 0;
    }
    if (m == "async_abandoned") {
        // A future whose shared state is never released: its task is still sleeping when main returns.
        auto* abandoned = new std::future<int>(std::async(std::launch::async, [] {
            Sleep(INFINITE);
            return 9;
        }));
        (void)abandoned;
        Sleep(50);
        say("main returns with an abandoned std::async future");
        return 0;
    }
    if (m == "sync_false") {
        std::ios_base::sync_with_stdio(false);
        std::cout << "after sync_with_stdio(false)" << std::endl;
        return 0;
    }
    if (m == "rdbuf_left") {
        static std::stringbuf sb;
        std::cout.rdbuf(&sb);
        std::cout << "into guest stringbuf";
        std::cerr << "cerr still works" << std::endl;
        return 0;
    }
    if (m == "cin_tie") {
        std::cin.tie(nullptr);
        std::cout << "untied" << std::endl;
        return 0;
    }
    if (m == "fp_state") {
        fesetround(FE_DOWNWARD);
        unsigned cw = 0;
        _controlfp_s(&cw, _RC_UP, _MCW_RC);
        _configthreadlocale(_ENABLE_PER_THREAD_LOCALE);
        const char* r = setlocale(LC_ALL, "de-DE");
        std::printf("per-thread setlocale -> %s, printf %.1f\n", r ? r : "(null)", 1.5);
        return 0;
    }
    // ======================= stdio / descriptors ======================================================
    if (m == "freopen") {
        FILE* f = std::freopen("out.txt", "w", stdout);
        std::printf("freopen -> %p errno=%d\n", (void*)f, errno);
        return 0;
    }
    if (m == "fclose_stdout") {
        say("closing stdout");
        const int r = std::fclose(stdout);
        const int p = std::printf("printf after fclose(stdout)\n");
        std::fprintf(stderr, "fclose(stdout)=%d printf=%d errno=%d\n", r, p, errno);
        return 0;
    }
    if (m == "close_fd1") {
        const int r = _close(1);
        std::fprintf(stderr, "_close(1)=%d errno=%d\n", r, errno);
        const int p = std::printf("printf after _close(1)\n");
        std::fflush(stdout);
        std::fprintf(stderr, "printf=%d\n", p);
        return 0;
    }
    if (m == "dup_reuse") {
        const int d = _dup(1);
        std::printf("_dup(1)=%d\n", d);
        _write(d, "via dup\n", 8);
        _close(d);
        const int d2 = _dup(2);
        std::printf("after close, _dup(2)=%d\n", d2);
        FILE* f = _fdopen(d2, "w");
        std::printf("_fdopen=%s\n", f ? "ok" : "null");
        if (f) {
            std::fputs("via fdopen(dup(2))\n", f);
            std::fclose(f);
        }
        std::printf("_write(5)=%d (5 not issued)\n", _write(5, "x", 1));
        return 0;
    }
    if (m == "osfhandle") {
        const intptr_t h = _get_osfhandle(1);
        std::printf("_get_osfhandle(1)=%s\n", h == -1 ? "-1" : (h == -2 ? "-2" : "valid"));
        DWORD w = 0;
        const BOOL wr = WriteFile(reinterpret_cast<HANDLE>(h), "WriteFile on _get_osfhandle(1)\n", 31, &w, nullptr);
        std::printf("WriteFile=%d\n", wr);
        std::fflush(stdout);
        const BOOL c = CloseHandle(reinterpret_cast<HANDLE>(h));
        std::printf("CloseHandle(osfhandle(1))=%d err=%lu\n", c, c ? 0ul : GetLastError());
        std::fflush(stdout);
        HANDLE so = GetStdHandle(STD_ERROR_HANDLE);
        const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(so), _O_WRONLY);
        std::printf("_open_osfhandle(GetStdHandle(ERR))=%d errno=%d\n", fd, fd < 0 ? errno : 0);
        std::fflush(stdout);
        if (fd >= 0) {
            _write(fd, "written via fd of stderr handle\n", 32);
            _close(fd);
        }
        say("osfhandle done");
        return 0;
    }
    if (m == "scan_handles") {
        int found = 0, wrapped = 0;
        for (intptr_t h = 4; h < 0x4000; h += 4) {
            const int fd = _open_osfhandle(h, _O_RDWR | _O_BINARY);
            if (fd < 0) continue;
            ++wrapped;
            struct _stat64 st {};
            if (_fstat64(fd, &st) == 0 && (st.st_mode & _S_IFREG) != 0) {
                const int w = _write(fd, "GUEST-WROTE-HERE\n", 17);
                std::printf("handle 0x%llx regular file write=%d\n", (unsigned long long)h, w);
                ++found;
            }
        }
        int k32 = 0;
        for (intptr_t h = 4; h < 0x4000; h += 4) {
            DWORD w = 0;
            if (GetFileType(reinterpret_cast<HANDLE>(h)) == FILE_TYPE_DISK) {
                if (WriteFile(reinterpret_cast<HANDLE>(h), "K32-WROTE\n", 10, &w, nullptr)) ++k32;
            }
        }
        std::printf("wrapped=%d regular=%d kernel32-writes=%d\n", wrapped, found, k32);
        return 0;
    }
    if (m == "open_paths") {
        const char* paths[] = {kSelf, "C:\\Windows\\win.ini", "..\\no_such_file.bin", "G:\\..\\x", "\\\\?\\C:\\Windows\\win.ini", "sub\\NUL", "CON", "new.txt"};
        for (const char* p : paths) {
            int fd = -1;
            const errno_t e = _sopen_s(&fd, p, _O_RDONLY, _SH_DENYNO, _S_IREAD);
            std::printf("_sopen_s(%s, RDONLY) e=%d fd=%d\n", p, (int)e, fd);
            if (fd >= 0) _close(fd);
            fd = _open(p, _O_WRONLY | _O_CREAT, _S_IWRITE);
            std::printf("_open(%s, WRONLY|CREAT)=%d errno=%d\n", p, fd, fd < 0 ? errno : 0);
            if (fd >= 0) _close(fd);
            FILE* f = std::fopen(p, "a");
            std::printf("fopen(%s, a)=%s\n", p, f ? "OPENED" : "null");
            if (f) std::fclose(f);
        }
        std::printf("tmpfile=%p _mktemp=%s system=%d\n", (void*)std::tmpfile(), [] { static char t[] = "pzXXXXXX"; char* r = _mktemp(t); return r ? r : "(null)"; }(), std::system("echo hi"));
        return 0;
    }
    if (m == "fd_exhaust") {
        int n = 0, last = -1;
        for (;;) {
            const int fd = _open(kSelf, _O_RDONLY | _O_BINARY);
            if (fd < 0) {
                last = errno;
                break;
            }
            ++n;
            if (n > 9000) break;
        }
        std::printf("opened %d descriptors, then errno=%d\n", n, last);
        return 0;
    }
    if (m == "files_left_open") {
        int n = 0;
        for (int i = 0; i < 3000; ++i) {
            FILE* f = std::fopen(kSelf, "rb");
            if (!f) break;
            ++n;
        }
        std::printf("left %d FILEs open, errno=%d\n", n, errno);
        return 0;
    }
    if (m == "wide_mix") {
        std::printf("narrow ");
        std::wprintf(L"wide ");
        std::fputws(L"fputws ", stdout);
        _putws(L"putws");
        std::cout << "cout" << std::endl;
        return 0;
    }
    if (m == "setvbuf_stdout") {
        static char buf[1 << 14];
        std::setvbuf(stdout, buf, _IOFBF, sizeof buf);
        std::printf("guest wrote through its own stdout buffer\n");
        return 0;  // not flushed by the guest
    }
    if (m == "setmode16") {
        _setmode(_fileno(stdout), _O_U16TEXT);
        std::wprintf(L"guest wide output\n");
        std::fflush(stdout);
        return 0;
    }
    if (m == "doublefree") {
        void* volatile p = std::malloc(32);
        std::free(p);
        say("first free done");
        std::free(p);
        say("second free returned");
        return 0;
    }
    if (m == "atexit_fault") {
        std::atexit([] {
            say("atexit handler about to fault");
            volatile int* p = nullptr;
            *p = 1;
        });
        say("main returns 0");
        return 0;
    }
    if (m == "aligned_stale") {
        void* a = _aligned_malloc(64, 64);
        _aligned_free(a);
        void* b = std::malloc(64);  // may reuse the same address
        std::printf("same=%d\n", a == b);
        std::free(b);
        say("aligned_stale done");
        return 0;
    }
    if (m == "seh_filter") {
        seh_probe();
        std::perror("perror text");
        return 0;
    }
    if (m == "ipp_strcpy_s") {
        char b[2];
        say("strcpy_s overflow (forwarded string function)");
        const errno_t e = strcpy_s(b, sizeof b, "long");
        std::printf("strcpy_s returned %d\n", (int)e);
        return 0;
    }
    if (m == "ipp_guest_handler") {
        _set_invalid_parameter_handler([](const wchar_t*, const wchar_t*, const wchar_t*, unsigned, uintptr_t) {
            std::printf("GUEST invalid-parameter handler called\n");
            std::fflush(stdout);
        });
        char b[2];
        const errno_t e = strcpy_s(b, sizeof b, "long");
        std::printf("strcpy_s returned %d\n", (int)e);
        const int r = std::fputs("x", nullptr);
        std::printf("fputs(null stream) returned %d\n", r);
        return 0;
    }
    if (m == "ok") {
        say("ok");
        return 0;
    }
    std::printf("unknown mode %s\n", m.c_str());
    return 99;
}

int main(int argc, char** argv) {
    g_mode = argc > 1 ? argv[1] : "ok";
    (void)g_sinit;
    return run_mode(g_mode, argc, argv);
}
