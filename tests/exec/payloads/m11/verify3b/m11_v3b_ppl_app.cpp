// SPDX-License-Identifier: GPL-3.0-or-later
// Verifier V3-B guest for concrt140 (ADR-062 unresolved question: the parallel_for fault). A stock /MD
// console program; argv[1] names one case. Kept apart from m11_v3b_app so that only this EXE imports
// concrt140.dll.
#include <windows.h>
#include <ppl.h>

#include <atomic>
#include <cstdio>
#include <cstring>

static void say(const char* s) {
    DWORD w = 0;
    const HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    WriteFile(h, s, static_cast<DWORD>(std::strlen(s)), &w, nullptr);
    WriteFile(h, "\n", 1, &w, nullptr);
}

int main(int argc, char** argv) {
    const char* m = argc > 1 ? argv[1] : "";
    char line[200];
    if (std::strcmp(m, "ppl_for") == 0) {
        std::atomic<long long> sum{0};
        concurrency::parallel_for(0, 10000, [&sum](int i) { sum.fetch_add(i); });
        std::snprintf(line, sizeof line, "parallel_for sum=%lld", sum.load());
        say(line);
        return 0;
    }
    if (std::strcmp(m, "ppl_invoke") == 0) {
        int a = 0, b = 0;
        concurrency::parallel_invoke([&a] { a = 1; }, [&b] { b = 2; });
        std::snprintf(line, sizeof line, "parallel_invoke %d %d", a, b);
        say(line);
        return 0;
    }
    if (std::strcmp(m, "ppl_cr") == 0) {
        // Only the scheduler: create and release the current-thread scheduler.
        concurrency::CurrentScheduler::Create(concurrency::SchedulerPolicy());
        say("scheduler created");
        concurrency::CurrentScheduler::Detach();
        say("scheduler detached");
        return 0;
    }
    if (std::strcmp(m, "ppl_cr_catch") == 0) {
        // The same as ppl_cr, but whatever scheduler creation throws is caught and named.
        try {
            concurrency::CurrentScheduler::Create(concurrency::SchedulerPolicy());
            say("scheduler created");
            concurrency::CurrentScheduler::Detach();
            say("scheduler detached");
        } catch (const concurrency::scheduler_resource_allocation_error& e) {
            std::snprintf(line, sizeof line, "scheduler_resource_allocation_error hr=0x%08lX",
                          static_cast<unsigned long>(e.get_error_code()));
            say(line);
        } catch (const std::exception& e) {
            std::snprintf(line, sizeof line, "std::exception: %s", e.what());
            say(line);
        } catch (...) {
            say("unknown exception");
        }
        return 0;
    }
    if (std::strcmp(m, "ok") == 0) {
        say("ok");
        return 0;
    }
    say("unknown case");
    return 100;
}
