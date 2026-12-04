// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace pz::exec::test {

struct ChildProcessResult {
    bool launched{false};
    bool timed_out{false};
    std::uint32_t exit_code{0};
    std::string stdout_text{};
    std::string stderr_text{};
};

[[nodiscard]] std::filesystem::path payload_path(std::string_view filename);
[[nodiscard]] std::vector<std::byte> read_binary_file(const std::filesystem::path& path);

[[nodiscard]] ChildProcessResult run_child_test_case(
    std::string_view case_name,
    std::uint32_t timeout_ms = 5000);

using ChildCaseFn = int (*)();
void register_child_case(std::string_view name, ChildCaseFn fn);
[[nodiscard]] int maybe_run_child_case(int argc, char** argv);

}  // namespace pz::exec::test
