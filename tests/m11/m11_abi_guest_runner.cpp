// SPDX-License-Identifier: GPL-3.0-or-later
// Milestone 11-A test runner: executes one guest EXE inside this host process through
// pz::abi::GuestProcess and reports how it ended. Used by pz_m11_abi_tests to compare a guest run
// with a native run of the same EXE (stdout and exit code) and to prove that guest exit paths
// leave the host process and its atexit table untouched.
//
// Usage: pz_m11_guest_runner <host_package_root> <exe_relative_path> [guest args...]
// Output (after the guest's own stdout):
//   RUNNER_DONE reason=<GuestExitReason> code=<exit code> stranded=<n> rejections=<n>
//   RUNNER_QUARANTINED stranded=<n> host=<n>   (only when the guest left stranded threads)
//   RUNNER_ATEXIT                    (printed by the host's own atexit handler, exactly once)
// Exit code: 0 when the guest ran (whatever its exit code), 2 on load failure, 3 on usage error.
//
// WP-E2 (ADR-061) host-survival epilogue, only when the environment variable
// PZ_M11_RUNNER_EPILOGUE is set: after the guest's teardown the host uses its own C and C++
// standard streams (HOST_PRINTF / HOST_STDERR / HOST_STDOUT_MODE / HOST_COUT lines) and, when
// PZ_M11_RUNNER_SECOND names an EXE, runs that second guest (one optional argument from
// PZ_M11_RUNNER_SECOND_ARG) and prints HOST_SECOND reason=<r> code=<c> (or HOST_SECOND
// create-failed|load-failed <error>).
//
// WP-E3 (W2A-3): PZ_M11_RUNNER_DRAIN_MS sets GuestProcessConfig::drain_timeout of the first guest;
// PZ_M11_RUNNER_SLEEP_AFTER=<ms> keeps the host alive (sleeping) that long after the teardown,
// before the epilogue, so a stranded guest thread can run on after the teardown; afterwards it
// prints RUNNER_AFTER_SLEEP active=<guest threads still running>.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <fcntl.h>
#include <io.h>

#include <chrono>

#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "pz/abi/guest_process.hpp"

namespace {

void host_atexit_marker() {
    std::printf("RUNNER_ATEXIT\n");
    std::fflush(stdout);
}

std::wstring env_or_empty(const wchar_t* name) {
    wchar_t* value = nullptr;
    std::size_t len = 0;
    if (_wdupenv_s(&value, &len, name) != 0 || value == nullptr) {
        return {};
    }
    std::wstring s{value};
    std::free(value);
    return s;
}

void host_epilogue(const wchar_t* package_root) {
    std::printf("HOST_PRINTF after-teardown\n");
    std::fflush(stdout);
    std::fprintf(stderr, "HOST_STDERR after-teardown\n");
    std::fflush(stderr);
    const int prev = _setmode(_fileno(stdout), _O_TEXT);
    std::printf("HOST_STDOUT_MODE %s\n", prev == _O_TEXT ? "text" : "changed");
    std::fflush(stdout);
    std::cout << "HOST_COUT " << 255 << ' ' << 1234567 << ' ' << 1.5 << std::endl;

    const std::wstring second = env_or_empty(L"PZ_M11_RUNNER_SECOND");
    if (second.empty()) {
        return;
    }
    pz::abi::GuestProcessConfig cfg{};
    cfg.host_package_root = package_root;
    cfg.exe_relative_path = second;
    if (const std::wstring arg = env_or_empty(L"PZ_M11_RUNNER_SECOND_ARG"); !arg.empty()) {
        cfg.arguments.push_back(arg);
    }
    auto gp = pz::abi::GuestProcess::create(std::move(cfg));
    if (!gp.has_value()) {
        std::printf("HOST_SECOND create-failed %s\n", std::string{gp.error().message}.c_str());
        std::fflush(stdout);
        return;
    }
    if (auto loaded = (*gp)->load(); !loaded.has_value()) {
        std::printf("HOST_SECOND load-failed %s\n", loaded.error().detail.c_str());
        std::fflush(stdout);
        return;
    }
    auto status = (*gp)->run();
    (*gp)->teardown();
    if (!status.has_value()) {
        std::printf("HOST_SECOND run-failed\n");
    } else {
        std::printf("HOST_SECOND reason=%s code=%u\n", std::string{pz::abi::to_string(status->reason)}.c_str(),
                    status->exit_code);
    }
    std::fflush(stdout);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: pz_m11_guest_runner <package_root> <exe> [args...]\n");
        return 3;
    }
    if (std::atexit(host_atexit_marker) != 0) {
        return 3;
    }
    pz::abi::GuestProcessConfig cfg{};
    cfg.host_package_root = argv[1];
    cfg.exe_relative_path = argv[2];
    for (int i = 3; i < argc; ++i) {
        cfg.arguments.emplace_back(argv[i]);
    }
    if (const std::wstring drain = env_or_empty(L"PZ_M11_RUNNER_DRAIN_MS"); !drain.empty()) {
        cfg.drain_timeout = std::chrono::milliseconds{std::wcstoul(drain.c_str(), nullptr, 10)};
    }
    auto gp = pz::abi::GuestProcess::create(std::move(cfg));
    if (!gp.has_value()) {
        std::printf("RUNNER_CREATE_ERROR %s\n", std::string{gp.error().message}.c_str());
        std::fflush(stdout);
        return 2;
    }
    auto loaded = (*gp)->load();
    if (!loaded.has_value()) {
        std::printf("RUNNER_LOAD_ERROR module=%s symbol=%s detail=%s\n", loaded.error().module.c_str(),
                    loaded.error().symbol.c_str(), loaded.error().detail.c_str());
        std::fflush(stdout);
        return 2;
    }
    auto status = (*gp)->run();
    const auto metrics = (*gp)->metrics();
    (*gp)->teardown();
    if (!status.has_value()) {
        std::printf("RUNNER_RUN_ERROR %s\n", std::string{status.error().message}.c_str());
        std::fflush(stdout);
        return 2;
    }
    std::printf("RUNNER_DONE reason=%s code=%u stranded=%zu rejections=%llu\n",
                std::string{pz::abi::to_string(status->reason)}.c_str(), status->exit_code,
                status->stranded_threads, static_cast<unsigned long long>(metrics.runtime_rejections));
    if (status->quarantined) {
        // WP-E3 (W2A-3): the guest left stranded threads; the host process is quarantined.
        std::printf("RUNNER_QUARANTINED stranded=%zu host=%zu\n", status->stranded_threads,
                    pz::abi::GuestProcess::host_quarantine_stranded_threads());
    }
    std::fflush(stdout);
    if (const std::wstring sleep_after = env_or_empty(L"PZ_M11_RUNNER_SLEEP_AFTER"); !sleep_after.empty()) {
        Sleep(static_cast<DWORD>(std::wcstoul(sleep_after.c_str(), nullptr, 10)));
        // A quarantined guest keeps its whole stack (teardown frees nothing), so its thread count is
        // still observable: 0 means every stranded thread ran on after the teardown and ended.
        std::printf("RUNNER_AFTER_SLEEP active=%zu\n", (*gp)->metrics().active_threads);
        std::fflush(stdout);
    }
    if (!env_or_empty(L"PZ_M11_RUNNER_EPILOGUE").empty()) {
        gp->reset();
        host_epilogue(argv[1]);
    }
    return 0;
}
