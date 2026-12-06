// SPDX-License-Identifier: GPL-3.0-or-later
// M11-A WP-T (ADR-060) stock-toolchain static-TLS conformance guest.
//
// An ordinary MSVC /MD /O2 C++ console program with no Project Zero headers. Built with the
// reference toolchain, its static-TLS template (.tls, .tls$, .tls$ZZZ) is merged into .rdata and
// its code addresses thread-local data relative to StartAddressOfRawData. It uses:
//   - a thread_local int with a non-zero initializer,
//   - a thread_local array,
//   - a thread_local object with a non-trivial constructor and destructor that print,
//   - a function-local static with a non-trivial constructor (thread-safe static init,
//     _Init_thread_epoch lives in static TLS),
//   - two std::threads that each modify their own copies while both are alive.
// Every step is sequenced so stdout is identical run to run, natively and as a guest.
// Exit code: 37 when every check passed, 1 otherwise.

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <thread>

namespace {

constexpr int kExitOk = 37;

std::atomic<int> g_ctor_seq{0};
std::atomic<int> g_failures{0};

void check(bool ok, const char* name) {
    std::printf("check %s %s\n", name, ok ? "ok" : "FAILED");
    std::fflush(stdout);
    if (!ok) {
        g_failures.fetch_add(1);
    }
}

struct TlsReporter {
    TlsReporter() : seq(g_ctor_seq.fetch_add(1) + 1) {
        std::printf("tls-object ctor seq=%d\n", seq);
        std::fflush(stdout);
    }
    ~TlsReporter() {
        std::printf("tls-object dtor seq=%d owner=%s value=%d\n", seq, owner, value);
        std::fflush(stdout);
    }
    TlsReporter(const TlsReporter&) = delete;
    TlsReporter& operator=(const TlsReporter&) = delete;

    int seq;
    const char* owner{"unset"};
    int value{0};
};

thread_local int t_counter = 42;
thread_local int t_array[8] = {1, 2, 3, 4, 5, 6, 7, 8};
thread_local TlsReporter t_reporter;

struct LocalStatic {
    explicit LocalStatic(int v) : value(v) {
        std::printf("local-static ctor value=%d\n", v);
        std::fflush(stdout);
    }
    int value;
};

LocalStatic& local_static() {
    static LocalStatic instance(1234);
    return instance;
}

int array_sum() {
    int s = 0;
    for (const int v : t_array) {
        s += v;
    }
    return s;
}

struct WorkerReport {
    int initial_counter{0};
    int initial_sum{0};
    int modified_counter{0};
    int final_counter{0};
    int final_sum{0};
    int reporter_seq{0};
    int local_static_value{0};
    std::uintptr_t counter_address{0};
};

std::atomic<int> g_ready1{0};
std::atomic<int> g_ready2{0};
std::atomic<int> g_go1{0};
std::atomic<int> g_go2{0};

void wait_for(const std::atomic<int>& flag) {
    while (flag.load(std::memory_order_acquire) == 0) {
        std::this_thread::yield();
    }
}

void worker(const char* name, int delta, std::atomic<int>* ready, const std::atomic<int>* go, WorkerReport* out) {
    out->initial_counter = t_counter;
    out->initial_sum = array_sum();
    t_counter += delta;
    for (int& v : t_array) {
        v *= delta;
    }
    out->modified_counter = t_counter;
    out->reporter_seq = t_reporter.seq;
    out->local_static_value = local_static().value;
    out->counter_address = reinterpret_cast<std::uintptr_t>(&t_counter);
    t_reporter.owner = name;
    t_reporter.value = t_counter;
    ready->store(1, std::memory_order_release);
    // Both workers are alive with modified copies before either reads its values back.
    wait_for(*go);
    out->final_counter = t_counter;
    out->final_sum = array_sum();
}

void print_report(const char* name, const WorkerReport& r) {
    std::printf("%s initial-counter=%d initial-sum=%d modified-counter=%d final-counter=%d final-sum=%d "
                "reporter-seq=%d local-static=%d\n",
                name, r.initial_counter, r.initial_sum, r.modified_counter, r.final_counter, r.final_sum,
                r.reporter_seq, r.local_static_value);
    std::fflush(stdout);
}

}  // namespace

int main() {
    std::printf("m11-tls-stock-app start\n");
    std::fflush(stdout);

    // Main thread: template values, then its own modification.
    std::printf("main initial-counter=%d initial-sum=%d reporter-seq=%d\n", t_counter, array_sum(),
                t_reporter.seq);
    std::fflush(stdout);
    const int first = local_static().value;
    const int second = local_static().value;  // no second construction
    std::printf("main local-static first=%d second=%d\n", first, second);
    std::fflush(stdout);
    t_counter = 7;
    t_array[0] = 100;
    t_reporter.owner = "main";
    t_reporter.value = t_counter;
    const std::uintptr_t main_address = reinterpret_cast<std::uintptr_t>(&t_counter);

    WorkerReport r1{};
    WorkerReport r2{};
    std::thread t1(worker, "worker-1", 10, &g_ready1, &g_go1, &r1);
    wait_for(g_ready1);
    std::thread t2(worker, "worker-2", 100, &g_ready2, &g_go2, &r2);
    wait_for(g_ready2);
    std::printf("both workers alive\n");
    std::fflush(stdout);
    g_go1.store(1, std::memory_order_release);
    t1.join();
    g_go2.store(1, std::memory_order_release);
    t2.join();

    print_report("worker-1", r1);
    print_report("worker-2", r2);
    std::printf("main final-counter=%d final-sum=%d\n", t_counter, array_sum());
    std::fflush(stdout);

    check(r1.initial_counter == 42 && r2.initial_counter == 42 && r1.initial_sum == 36 && r2.initial_sum == 36,
          "template-per-thread");
    check(r1.final_counter == 52 && r1.final_sum == 360 && r2.final_counter == 142 && r2.final_sum == 3600,
          "independent-copies");
    check(t_counter == 7 && array_sum() == 135, "main-copy-untouched");
    check(r1.counter_address != r2.counter_address && r1.counter_address != main_address &&
              r2.counter_address != main_address,
          "distinct-addresses");
    check(r1.reporter_seq != r2.reporter_seq && r1.reporter_seq != t_reporter.seq && g_ctor_seq.load() == 3,
          "one-tls-object-per-thread");
    check(first == 1234 && second == 1234 && r1.local_static_value == 1234 && r2.local_static_value == 1234,
          "local-static-once");

    const int failures = g_failures.load();
    std::printf("m11-tls-stock-app failures=%d\n", failures);
    std::fflush(stdout);
    return failures == 0 ? kExitOk : 1;
}
