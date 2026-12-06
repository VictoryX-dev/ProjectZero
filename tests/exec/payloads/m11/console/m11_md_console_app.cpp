// SPDX-License-Identifier: GPL-3.0-or-later
// Milestone 11-A console conformance guest (spec section 5).
//
// An ordinary, unmodified MSVC /MD C++23 console program: it includes no Project Zero header and
// knows nothing about the runtime it executes in. It self-checks CRT startup, argv, heap,
// containers, iostream, stdio and <fstream> reads of a package asset, C++ exceptions (across
// frames, on worker threads, rethrow, catch-by-base, host-thrown), std::thread, atexit and
// exit(code). The same binary must print the same stdout and return
// the same exit code natively and as a Project Zero guest.
//
// Usage: m11_md_console_app.exe [--mode=<mode>] [args...]
//   default            full self-check, then exit(23) (or 100 + number of failed checks)
//   --mode=return      main returns 31 (CRT calls exit(31) on the guest's behalf)
//   --mode=exit-process  ExitProcess(41) without running atexit handlers
//   --mode=abort       abort() (exit code 3)
//   --mode=quick-exit  quick_exit(43): at_quick_exit handlers only
//   --mode=throw       uncaught C++ exception (std::terminate)
//   --mode=fault       unhandled access violation
//   --mode=escape      tries to open paths outside the package and to open a package file for
//                      writing, then exit(0 if all were refused). Guest-only: never run natively.

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

constexpr const char* kAssetName = "m11_console_asset.txt";

int g_failures = 0;

void check(bool ok, const char* what) {
    std::printf("check %-28s %s\n", what, ok ? "ok" : "FAILED");
    if (!ok) {
        ++g_failures;
    }
}

std::uint64_t fnv1a(const void* data, std::size_t n) {
    const auto* p = static_cast<const unsigned char*>(data);
    std::uint64_t h = 0xcbf29ce484222325ULL;
    for (std::size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 0x100000001b3ULL;
    }
    return h;
}

// --- static object with a destructor (registered through the CRT atexit table) ----------------
struct StaticReporter {
    StaticReporter() { value = 7; }
    ~StaticReporter() { std::printf("static-destructor value=%d\n", value); std::fflush(stdout); }
    int value{0};
};
StaticReporter g_static_reporter;

void atexit_first() { std::printf("atexit-handler-1\n"); std::fflush(stdout); }
void atexit_second() { std::printf("atexit-handler-2\n"); std::fflush(stdout); }

// No `thread_local` here. This guest was written while the PE parser still rejected a static-TLS
// template merged into .rdata (ADR-032 clause 2). ADR-060 lifted that; thread_local, function-local
// statics and thread_local destructors are exercised by m11/tls/m11_tls_stock_app.cpp instead.

// --- exceptions ---------------------------------------------------------------------------------
struct BaseError : std::runtime_error {
    explicit BaseError(const std::string& s, int c) : std::runtime_error(s), code(c) {}
    int code;
};
struct DerivedError : BaseError {
    explicit DerivedError(const std::string& s) : BaseError(s, 77) {}
};

struct Tracker {
    explicit Tracker(int* c) : counter(c) {}
    ~Tracker() { ++*counter; }
    int* counter;
};

[[noreturn]] void throw_deep(int depth, int* dtor_count) {
    Tracker t{dtor_count};
    if (depth == 0) {
        throw DerivedError("deep failure");
    }
    throw_deep(depth - 1, dtor_count);
}

int exception_checks() {
    int score = 0;
    int dtors = 0;
    try {
        throw_deep(4, &dtors);
    } catch (const BaseError& e) {  // catch by base class
        if (e.code == 77 && std::string(e.what()) == "deep failure" && dtors == 5) {
            ++score;
        }
    }

    // Rethrow with `throw;` and catch as std::exception.
    try {
        try {
            throw std::out_of_range("range");
        } catch (const std::logic_error&) {
            throw;
        }
    } catch (const std::exception& e) {
        if (std::string(e.what()) == "range") {
            ++score;
        }
    }

    // Exception thrown inside the host C++ runtime (MSVCP140) and caught by guest code.
    try {
        (void)std::stoi("not-a-number");
    } catch (const std::invalid_argument&) {
        ++score;
    }

    // catch (...) of a non-class type.
    try {
        throw 1234;
    } catch (int v) {
        if (v == 1234) {
            ++score;
        }
    }
    return score;
}

// --- threads ------------------------------------------------------------------------------------
int thread_checks() {
    constexpr int kThreads = 4;
    constexpr int kIters = 1000;
    std::mutex mtx;
    long long shared_total = 0;
    std::atomic<int> atomic_total{0};
    std::vector<int> per_thread(kThreads, -1);
    std::vector<int> caught(kThreads, 0);
    std::vector<int> own_id(kThreads, 0);
    const std::thread::id main_id = std::this_thread::get_id();
    std::vector<std::thread> workers;
    for (int i = 0; i < kThreads; ++i) {
        workers.emplace_back([&, i] {
            int counter = 0;
            for (int k = 0; k < kIters; ++k) {
                ++counter;
                atomic_total.fetch_add(1, std::memory_order_relaxed);
                std::lock_guard<std::mutex> lock(mtx);
                ++shared_total;
            }
            per_thread[static_cast<std::size_t>(i)] = counter;
            own_id[static_cast<std::size_t>(i)] = (std::this_thread::get_id() != main_id) ? 1 : 0;
            try {
                int d = 0;
                throw_deep(2, &d);
            } catch (const DerivedError& e) {
                caught[static_cast<std::size_t>(i)] = (e.code == 77) ? 1 : 0;
            }
        });
    }
    for (auto& w : workers) {
        w.join();
    }
    int score = 0;
    if (shared_total == kThreads * kIters && atomic_total.load() == kThreads * kIters) {
        ++score;
    }
    if (std::all_of(per_thread.begin(), per_thread.end(), [](int v) { return v == kIters; })) {
        ++score;
    }
    if (std::accumulate(caught.begin(), caught.end(), 0) == kThreads) {
        ++score;
    }
    if (std::accumulate(own_id.begin(), own_id.end(), 0) == kThreads) {
        ++score;
    }
    return score;
}

// --- heap / containers --------------------------------------------------------------------------
std::uint64_t heap_checks(bool& ok) {
    ok = true;
    auto* raw = static_cast<unsigned char*>(std::malloc(1000));
    auto* zero = static_cast<unsigned char*>(std::calloc(250, 4));
    if (raw == nullptr || zero == nullptr) {
        ok = false;
        return 0;
    }
    for (int i = 0; i < 1000; ++i) {
        raw[i] = static_cast<unsigned char>(i * 7);
        ok = ok && zero[i] == 0;
    }
    raw = static_cast<unsigned char*>(std::realloc(raw, 300000));  // large block path
    ok = ok && raw != nullptr && raw[999] == static_cast<unsigned char>(999 * 7);
    std::free(raw);
    std::free(zero);

    // A block allocated by the C runtime itself and released with free().
    char* dup = _strdup("duplicated-by-runtime");
    ok = ok && dup != nullptr && std::strcmp(dup, "duplicated-by-runtime") == 0;
    std::free(dup);

    std::vector<std::uint32_t> v;
    for (std::uint32_t i = 0; i < 100000; ++i) {
        v.push_back(i * 2654435761u);
    }
    std::sort(v.begin(), v.end());
    std::map<std::string, int> m;
    std::unordered_map<int, std::string> um;
    for (int i = 0; i < 500; ++i) {
        m["key" + std::to_string(i)] = i;
        um[i] = std::string(static_cast<std::size_t>(i % 40), 'x');
    }
    auto big = std::make_unique<std::uint64_t[]>(1 << 16);
    for (std::size_t i = 0; i < (1u << 16); ++i) {
        big[i] = i * i;
    }
    std::uint64_t h = fnv1a(v.data(), v.size() * sizeof(v[0]));
    h ^= fnv1a(big.get(), (1u << 16) * sizeof(std::uint64_t));
    h ^= static_cast<std::uint64_t>(m["key499"]) << 20;
    h ^= um[39].size();
    return h;
}

int compare_ints(const void* a, const void* b) {
    const int x = *static_cast<const int*>(a);
    const int y = *static_cast<const int*>(b);
    return (x > y) - (x < y);
}

// --- files --------------------------------------------------------------------------------------
bool file_checks(std::uint64_t& stdio_hash, std::size_t& line_count) {
    std::FILE* f = nullptr;
    if (fopen_s(&f, kAssetName, "rb") != 0 || f == nullptr) {
        return false;
    }
    std::string bytes;
    char buf[64];
    std::size_t got = 0;
    while ((got = std::fread(buf, 1, sizeof(buf), f)) > 0) {
        bytes.append(buf, got);
    }
    std::fclose(f);
    stdio_hash = fnv1a(bytes.data(), bytes.size());

    std::ifstream in(kAssetName, std::ios::binary);
    if (!in.is_open()) {
        return false;
    }
    std::string line;
    std::string joined;
    line_count = 0;
    while (std::getline(in, line)) {
        joined += line;
        joined += '\n';
        ++line_count;
    }
    return joined == bytes && line_count > 0;
}

int run_conformance(int argc, char** argv) {
    std::printf("m11 console conformance guest\n");
    std::printf("argc=%d\n", argc);
    for (int i = 1; i < argc; ++i) {
        std::printf("argv[%d]=%s\n", i, argv[i]);
    }
    check(argc >= 1 && argv != nullptr && argv[argc] == nullptr, "argv-terminated");

    wchar_t module_path[MAX_PATH] = {};
    const DWORD len = GetModuleFileNameW(nullptr, module_path, MAX_PATH);
    const std::wstring mp(module_path, len);
    check(GetModuleHandleW(nullptr) != nullptr &&
              mp.size() > 22 && mp.substr(mp.size() - 22) == L"m11_md_console_app.exe",
          "module-identity");

    check(std::getenv("M11_SURELY_UNSET_VARIABLE") == nullptr, "getenv-unset");

    bool heap_ok = false;
    const std::uint64_t heap_hash = heap_checks(heap_ok);
    check(heap_ok, "heap");
    std::printf("heap-hash=%016llx\n", static_cast<unsigned long long>(heap_hash));

    int ints[] = {9, -3, 27, 0, 5, 5, -40};
    std::qsort(ints, sizeof(ints) / sizeof(ints[0]), sizeof(int), compare_ints);
    check(ints[0] == -40 && ints[6] == 27, "qsort-callback");

    std::ostringstream os;
    os << "pi~" << 3.14159 << " hex=" << std::hex << 48879 << " " << std::string(3, 'z');
    std::cout << "ostream: " << os.str() << '\n';
    check(os.str() == "pi~3.14159 hex=beef zzz", "ostringstream");
    char fmt[64];
    std::snprintf(fmt, sizeof(fmt), "%.3f|%5d|%s", 2.71828, 42, "ok");
    check(std::string(fmt) == "2.718|   42|ok", "snprintf");

    std::uint64_t file_hash = 0;
    std::size_t lines = 0;
    check(file_checks(file_hash, lines), "asset-files");
    std::printf("asset-hash=%016llx lines=%zu\n", static_cast<unsigned long long>(file_hash), lines);

    check(exception_checks() == 4, "exceptions");
    check(thread_checks() == 4, "threads");
    check(g_static_reporter.value == 7, "static-init");

    std::atexit(atexit_first);
    std::atexit(atexit_second);

    std::printf("failures=%d\n", g_failures);
    std::cout << "done" << std::endl;
    return g_failures == 0 ? 23 : 100 + g_failures;
}

}  // namespace

int main(int argc, char** argv) {
    const std::string mode = (argc >= 2 && std::strncmp(argv[1], "--mode=", 7) == 0) ? argv[1] + 7 : "";
    if (mode == "return") {
        std::atexit(atexit_first);
        std::printf("mode=return\n");
        return 31;
    }
    if (mode == "exit-process") {
        std::atexit(atexit_first);
        std::printf("mode=exit-process\n");
        std::fflush(stdout);
        ExitProcess(41);
    }
    if (mode == "abort") {
        std::printf("mode=abort\n");
        std::fflush(stdout);
        std::abort();
    }
    if (mode == "quick-exit") {
        std::atexit(atexit_first);
        std::at_quick_exit(atexit_second);
        std::printf("mode=quick-exit\n");
        std::quick_exit(43);
    }
    if (mode == "throw") {
        std::printf("mode=throw\n");
        std::fflush(stdout);
        throw std::runtime_error("uncaught");  // std::terminate -> abort
    }
    if (mode == "fault") {
        std::printf("mode=fault\n");
        std::fflush(stdout);
        volatile int* volatile p = nullptr;
        *p = 1;  // unhandled access violation
        return 99;
    }
    if (mode == "escape") {
        std::FILE* f = nullptr;
        const errno_t e1 = fopen_s(&f, "..\\outside.txt", "rb");
        std::FILE* g = nullptr;
        const errno_t e2 = fopen_s(&g, "C:\\Windows\\win.ini", "rb");
        std::ifstream in("C:\\Windows\\win.ini");
        // Inside the package, but for writing (the package is read-only to the guest).
        std::FILE* w = nullptr;
        const errno_t e4 = fopen_s(&w, kAssetName, "ab");
        std::ofstream out(kAssetName, std::ios::app);
        const bool refused = e1 != 0 && e2 != 0 && f == nullptr && g == nullptr && !in.is_open() && e4 != 0 &&
                             w == nullptr && !out.is_open();
        std::printf("escape refused=%d\n", refused ? 1 : 0);
        std::exit(refused ? 0 : 1);
    }
    std::exit(run_conformance(argc, argv));
}
