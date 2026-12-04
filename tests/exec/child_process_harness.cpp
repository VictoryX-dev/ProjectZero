// SPDX-License-Identifier: GPL-3.0-or-later
#include "child_process_harness.hpp"

#include <gtest/gtest.h>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <cstring>
#include <fstream>
#include <string>
#include <unordered_map>

namespace pz::exec::test {

namespace {

std::unordered_map<std::string, ChildCaseFn>& child_registry() {
    static std::unordered_map<std::string, ChildCaseFn> reg;
    return reg;
}

std::string read_pipe_all(HANDLE pipe) {
    std::string out;
    char buf[4096];
    DWORD bytes_read = 0;
    while (ReadFile(pipe, buf, sizeof(buf), &bytes_read, nullptr) && bytes_read > 0) {
        out.append(buf, bytes_read);
    }
    return out;
}

}  // namespace

std::filesystem::path payload_path(std::string_view filename) {
    return std::filesystem::path(PZ_PAYLOAD_DIR) / filename;
}

std::vector<std::byte> read_binary_file(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        return {};
    }
    const auto end_pos = file.tellg();
    if (end_pos <= 0) {
        return {};
    }
    std::vector<std::byte> bytes(static_cast<std::size_t>(end_pos));
    file.seekg(0, std::ios::beg);
    file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return bytes;
}

void register_child_case(std::string_view name, ChildCaseFn fn) {
    child_registry()[std::string(name)] = fn;
}

int maybe_run_child_case(int argc, char** argv) {
    constexpr std::string_view kPrefix = "--pz-child-case=";
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg.starts_with(kPrefix)) {
            SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
            const std::string case_name(arg.substr(kPrefix.size()));
            const auto& reg = child_registry();
            const auto it = reg.find(case_name);
            if (it == reg.end() || it->second == nullptr) {
                return 99;
            }
            return it->second();
        }
    }
    return -1;
}

ChildProcessResult run_child_test_case(
    std::string_view case_name,
    std::uint32_t timeout_ms) {
    ChildProcessResult result;

    wchar_t exe_path[MAX_PATH]{};
    const DWORD path_len = GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
    if (path_len == 0 || path_len >= MAX_PATH) {
        return result;
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE stdout_read = nullptr;
    HANDLE stdout_write = nullptr;
    HANDLE stderr_read = nullptr;
    HANDLE stderr_write = nullptr;
    if (!CreatePipe(&stdout_read, &stdout_write, &sa, 0) ||
        !CreatePipe(&stderr_read, &stderr_write, &sa, 0)) {
        if (stdout_read != nullptr) CloseHandle(stdout_read);
        if (stdout_write != nullptr) CloseHandle(stdout_write);
        if (stderr_read != nullptr) CloseHandle(stderr_read);
        if (stderr_write != nullptr) CloseHandle(stderr_write);
        return result;
    }
    SetHandleInformation(stdout_read, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(stderr_read, HANDLE_FLAG_INHERIT, 0);

    std::wstring cmd = L"\"";
    cmd += exe_path;
    cmd += L"\" --pz-child-case=";
    for (char c : case_name) {
        cmd.push_back(static_cast<wchar_t>(c));
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = stdout_write;
    si.hStdError = stderr_write;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

    PROCESS_INFORMATION pi{};
    const BOOL created = CreateProcessW(
        exe_path,
        cmd.data(),
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW,
        nullptr,
        nullptr,
        &si,
        &pi);

    CloseHandle(stdout_write);
    CloseHandle(stderr_write);

    if (!created) {
        CloseHandle(stdout_read);
        CloseHandle(stderr_read);
        return result;
    }

    result.launched = true;
    const DWORD wait_res = WaitForSingleObject(pi.hProcess, timeout_ms);
    if (wait_res == WAIT_TIMEOUT) {
        result.timed_out = true;
        TerminateProcess(pi.hProcess, 254);
        WaitForSingleObject(pi.hProcess, 1000);
    }

    DWORD code = 255;
    GetExitCodeProcess(pi.hProcess, &code);
    result.exit_code = static_cast<std::uint32_t>(code);

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    result.stdout_text = read_pipe_all(stdout_read);
    result.stderr_text = read_pipe_all(stderr_read);
    CloseHandle(stdout_read);
    CloseHandle(stderr_read);

    return result;
}

}  // namespace pz::exec::test

int main(int argc, char** argv) {
    const int child_rc = pz::exec::test::maybe_run_child_case(argc, argv);
    if (child_rc >= 0) {
        return child_rc;
    }
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
