// SPDX-License-Identifier: GPL-3.0-or-later
// Runtime conformance matrix (package R5): host program for ONE guest run in private-runtime mode.
//
// Usage: pz_m11_rtmatrix_host <guest_exe> <case> private <guest_stdout_file> <guest_stderr_file> [timeout_ms]
//
// It runs "<guest_exe> <case>" as a guest of the runtime with its guest-private C/C++ runtime (ADR-062;
// the only runtime mode), with the guest's standard output and error captured in the two named files. Afterwards it
// proves that this host process still works - its own printf, cout, fopen and a std::thread
// create/join loop - and then runs a second guest (the same EXE, case "ok") in the same process.
// Every case runs in a child process of the test because several cases hang or kill a host that
// shares the runtime instance, and some leave stranded threads.
//
// Machine-readable output on the host's own standard output, one record per line (the guest's output
// never goes there):
//   PZRTM_RESULT reason=<GuestExitReason> code=<decimal> stranded=<n> quarantined=<0|1>
//   PZRTM_LOAD_ERROR <text>              (instead of PZRTM_RESULT when create/load/run failed)
//   PZRTM_HOST printf=<0|1> cout=<0|1> fopen=<0|1> threads=<0|1>
//   PZRTM_SECOND reason=<r> code=<decimal> stranded=<n>   or   PZRTM_SECOND failed <text>
//   PZRTM_END
// Exit code: 0 when the host got to the end (whatever the guests did), 3 on a usage error, 2 when the
// first guest could not be run at all.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

#include "pz/abi/guest_process.hpp"

namespace {

// Redirects the C runtime's descriptor 1 or 2 into a file for the lifetime of the object. The C
// runtime keeps the process standard handles in step with descriptors 0 to 2, so the guest's
// standard handles are the file.
class DescriptorRedirect {
public:
    DescriptorRedirect(int fd, const std::filesystem::path& file) : fd_(fd) {
        (void)std::fflush(nullptr);
        saved_ = _dup(fd);
        int target = -1;
        if (saved_ >= 0 && _wsopen_s(&target, file.c_str(), _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY, _SH_DENYNO,
                                     _S_IREAD | _S_IWRITE) == 0) {
            active_ = _dup2(target, fd) == 0;
            (void)_close(target);
        }
    }
    ~DescriptorRedirect() {
        restore();
    }
    DescriptorRedirect(const DescriptorRedirect&) = delete;
    DescriptorRedirect& operator=(const DescriptorRedirect&) = delete;

    [[nodiscard]] bool active() const noexcept {
        return active_;
    }

    void restore() noexcept {
        (void)std::fflush(nullptr);
        if (saved_ >= 0) {
            (void)_dup2(saved_, fd_);
            (void)_close(saved_);
            saved_ = -1;
        }
        active_ = false;
    }

private:
    int fd_;
    int saved_{-1};
    bool active_{false};
};

struct GuestRun {
    bool ran{false};
    pz::abi::GuestExitStatus status{};
    std::string failure{};
};

// create + load + run + teardown of one guest process; never throws.
GuestRun run_guest(const std::filesystem::path& exe, const std::wstring& guest_case,
                   std::chrono::milliseconds timeout) {
    GuestRun result{};
    pz::abi::GuestProcessConfig cfg{};
    cfg.host_package_root = exe.parent_path();
    cfg.exe_relative_path = exe.filename();
    cfg.arguments.push_back(guest_case);
    cfg.timeout = timeout;
    auto gp = pz::abi::GuestProcess::create(std::move(cfg));
    if (!gp.has_value()) {
        result.failure = "create failed: " + std::string{gp.error().message};
        return result;
    }
    if (auto loaded = (*gp)->load(); !loaded.has_value()) {
        result.failure = "load failed: module=" + loaded.error().module + " symbol=" + loaded.error().symbol +
                         " detail=" + loaded.error().detail;
        return result;
    }
    auto status = (*gp)->run();
    (*gp)->teardown();
    if (!status.has_value()) {
        result.failure = "run failed: " + std::string{status.error().message};
        return result;
    }
    result.ran = true;
    result.status = *status;
    return result;
}

void print_status(const char* tag, const pz::abi::GuestExitStatus& st) {
    std::printf("%s reason=%s code=%u stranded=%zu quarantined=%d\n", tag,
                std::string{pz::abi::to_string(st.reason)}.c_str(), st.exit_code, st.stranded_threads,
                st.quarantined ? 1 : 0);
}

// The host's own C and C++ runtime must be unaffected by the guest that just ended.
void check_host_runtime() {
    const bool printf_ok = std::printf("PZRTM_NOTE host printf %d %.2f\n", 42, 2.5) > 0;
    std::cout << "PZRTM_NOTE host cout " << 1.25 << std::endl;
    const bool cout_ok = std::cout.good();

    bool fopen_ok = false;
    std::error_code ec;
    const std::filesystem::path tmp =
        std::filesystem::temp_directory_path(ec) / ("pz_rtmatrix_host_" + std::to_string(GetCurrentProcessId()) + ".tmp");
    if (!ec) {
        FILE* f = nullptr;
        if (fopen_s(&f, tmp.string().c_str(), "w+") == 0 && f != nullptr) {
            char back[8] = {};
            fopen_ok = std::fputs("x", f) >= 0 && std::fflush(f) == 0 && std::fseek(f, 0, SEEK_SET) == 0 &&
                       std::fgets(back, sizeof back, f) != nullptr && back[0] == 'x';
            (void)std::fclose(f);
        }
        (void)std::filesystem::remove(tmp, ec);
    }

    bool threads_ok = true;
    int counter = 0;
    for (int i = 0; i < 100; ++i) {
        std::thread t([&counter] { ++counter; });
        t.join();
    }
    threads_ok = counter == 100;
    std::printf("PZRTM_HOST printf=%d cout=%d fopen=%d threads=%d\n", printf_ok ? 1 : 0, cout_ok ? 1 : 0,
                fopen_ok ? 1 : 0, threads_ok ? 1 : 0);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 6 || std::wcscmp(argv[3], L"private") != 0) {
        std::fprintf(stderr,
                     "usage: pz_m11_rtmatrix_host <guest_exe> <case> private <guest_stdout> <guest_stderr> [timeout_ms]\n");
        return 3;
    }
    const std::filesystem::path exe{argv[1]};
    const std::wstring guest_case{argv[2]};
    std::chrono::milliseconds timeout{20000};
    if (argc > 6) {
        timeout = std::chrono::milliseconds{std::wcstol(argv[6], nullptr, 10)};
    }
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    GuestRun first{};
    {
        DescriptorRedirect out{1, argv[4]};
        DescriptorRedirect err{2, argv[5]};
        if (!out.active() || !err.active()) {
            out.restore();
            err.restore();
            std::printf("PZRTM_LOAD_ERROR cannot redirect the guest output\n");
            return 2;
        }
        first = run_guest(exe, guest_case, timeout);
    }
    if (first.ran) {
        print_status("PZRTM_RESULT", first.status);
    } else {
        std::printf("PZRTM_LOAD_ERROR %s\n", first.failure.c_str());
    }
    std::fflush(stdout);

    check_host_runtime();
    std::fflush(stdout);

    if (first.ran) {
        // Second guest: the same EXE, case "ok", output to the host's standard streams.
        const GuestRun second = run_guest(exe, L"ok", std::chrono::milliseconds{20000});
        std::fflush(stdout);
        if (second.ran) {
            print_status("PZRTM_SECOND", second.status);
        } else {
            std::printf("PZRTM_SECOND failed %s\n", second.failure.c_str());
        }
    }
    std::printf("PZRTM_END\n");
    std::fflush(stdout);
    return first.ran ? 0 : 2;
}
