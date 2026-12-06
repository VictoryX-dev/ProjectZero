// SPDX-License-Identifier: GPL-3.0-or-later
// The writable mounted drive (GuestProcessServices::mount_writable_drive): a console title's persistent storage.
//
//   M11WritableDrive.Mount*        the API on a created GuestProcess: the letter (Z, or Y when the package is Z:),
//                                  the same directory gives the same letter, a second directory, a missing
//                                  directory, a file, the package itself and a directory containing the package
//                                  are refused.
//   M11WritableDrive.Guest*        a stock /MD guest (tests/exec/payloads/m11/writable/m11_writable_drive_app.cpp)
//                                  runs in this process; a small test provider mounts a fresh temporary directory
//                                  from its attach(). The guest works on the drive through KERNEL32 and through
//                                  the C / C++ runtime; afterwards this test checks what is on disk. The refusal
//                                  cases check that nothing was created outside the directory, that the package is
//                                  unchanged, and that every refusal was recorded. A junction inside the directory
//                                  that points outside (created with "mklink /J", no elevation needed; the test is
//                                  skipped with a message when that fails) leads nowhere.
// Every temporary directory is removed at the end of its test.

#include <gtest/gtest.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "pz/abi/abi_provider.hpp"
#include "pz/abi/guest_process.hpp"

#if defined(PZ_M11_WRITABLE_DIR)

namespace {

namespace fs = std::filesystem;

using pz::abi::AbiProvider;
using pz::abi::AbiProviderContext;
using pz::abi::GuestExitReason;
using pz::abi::GuestExitStatus;
using pz::abi::GuestProcess;
using pz::abi::GuestProcessConfig;
using pz::abi::GuestRunFacts;

const fs::path kPackageDir{PZ_M11_WRITABLE_DIR};
constexpr const wchar_t* kExe = L"m11_writable_drive_app.exe";

std::string strip_cr(const std::string& s) {
    std::string o;
    o.reserve(s.size());
    for (const char c : s) {
        if (c != '\r') {
            o.push_back(c);
        }
    }
    return o;
}

// A fresh temporary directory, removed (with everything below it) at scope end.
class TempDir {
public:
    explicit TempDir(std::string_view tag) {
        path_ = fs::temp_directory_path() / ("pz_m11_wd_" + std::string{tag} + "_" + std::to_string(GetCurrentProcessId()) +
                                             "_" + std::to_string(GetTickCount64()));
        std::error_code ec;
        fs::remove_all(path_, ec);
        fs::create_directories(path_, ec);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    [[nodiscard]] const fs::path& path() const { return path_; }

private:
    fs::path path_;
};

std::string read_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// Every entry below `root`, relative, with '/' separators; directories end with '/'. Reparse points are listed
// and not entered.
std::set<std::string> tree(const fs::path& root) {
    std::set<std::string> out;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::none, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        std::string rel = it->path().lexically_relative(root).generic_string();  // never resolves a junction
        const bool link = it->is_symlink(ec) || fs::is_other(it->symlink_status(ec));
        const DWORD a = GetFileAttributesW(it->path().c_str());
        const bool reparse = a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT) != 0u;
        if (reparse || link) {
            out.insert(rel + "@");
            it.disable_recursion_pending();
            continue;
        }
        if (it->is_directory(ec)) {
            rel.push_back('/');
        }
        out.insert(rel);
    }
    return out;
}

std::string describe(const std::set<std::string>& s) {
    std::string o;
    for (const auto& e : s) {
        o += e + " ";
    }
    return o;
}

// The provider a console storage service would be: it mounts its directory when it is attached.
class MountingProvider final : public AbiProvider {
public:
    explicit MountingProvider(fs::path dir) : dir_(std::move(dir)) {}
    [[nodiscard]] std::string_view name() const noexcept override { return "m11_writable_drive_test"; }
    [[nodiscard]] pz::core::Status attach(const AbiProviderContext& ctx) noexcept override {
        if (ctx.process == nullptr) {
            return std::unexpected(
                pz::core::Error::make(pz::core::ErrorCategory::InvalidState, "no guest process services"));
        }
        auto r = ctx.process->mount_writable_drive(dir_);
        if (!r.has_value()) {
            return std::unexpected(r.error());
        }
        letter_ = *r;
        auto again = ctx.process->mount_writable_drive(dir_);
        same_letter_again_ = again.has_value() && *again == letter_;
        return pz::core::Status{};
    }
    void on_guest_process_exit() noexcept override {}
    [[nodiscard]] wchar_t letter() const { return letter_; }
    [[nodiscard]] bool same_letter_again() const { return same_letter_again_; }

private:
    fs::path dir_;
    wchar_t letter_{0};
    bool same_letter_again_{false};
};

struct GuestRun {
    bool loaded{false};
    std::string load_error;
    GuestExitStatus status{};
    GuestRunFacts facts{};
    std::string out;
    wchar_t letter{0};
    bool same_letter_again{false};
};

// Runs the guest in this process with a capture file as its standard output and error (as the other in-process
// M11 suites do).
GuestRun run_guest(const fs::path& mount_dir, std::vector<std::wstring> args) {
    GuestRun g{};
    const fs::path cap_path =
        fs::temp_directory_path() /
        ("pz_m11_wd_cap_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(GetTickCount64()) + ".txt");
    HANDLE cap = CreateFileW(cap_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (cap == INVALID_HANDLE_VALUE) {
        g.load_error = "cannot create the capture file";
        return g;
    }
    HANDLE cap_err = nullptr;
    (void)DuplicateHandle(GetCurrentProcess(), cap, GetCurrentProcess(), &cap_err, 0, FALSE, DUPLICATE_SAME_ACCESS);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    const HANDLE old_in = GetStdHandle(STD_INPUT_HANDLE);
    const HANDLE old_out = GetStdHandle(STD_OUTPUT_HANDLE);
    const HANDLE old_err = GetStdHandle(STD_ERROR_HANDLE);
    (void)SetStdHandle(STD_INPUT_HANDLE, nul);
    (void)SetStdHandle(STD_OUTPUT_HANDLE, cap);
    (void)SetStdHandle(STD_ERROR_HANDLE, cap_err);
    {
        MountingProvider provider{mount_dir};
        GuestProcessConfig cfg{};
        cfg.host_package_root = kPackageDir;
        cfg.exe_relative_path = kExe;
        cfg.arguments = std::move(args);
        cfg.timeout = std::chrono::seconds{60};
        cfg.providers.push_back(&provider);
        auto gp = GuestProcess::create(std::move(cfg));
        if (!gp.has_value()) {
            g.load_error = "GuestProcess::create failed";
        } else if (auto loaded = (*gp)->load(); !loaded.has_value()) {
            g.load_error = loaded.error().module + "!" + loaded.error().symbol + ": " + loaded.error().detail + " (" +
                           std::string{loaded.error().error.message} + ")";
        } else {
            g.loaded = true;
            if (auto st = (*gp)->run(); st.has_value()) {
                g.status = *st;
            }
            g.facts = (*gp)->run_facts();
        }
        if (gp.has_value()) {
            (*gp)->teardown();
        }
        g.letter = provider.letter();
        g.same_letter_again = provider.same_letter_again();
    }
    (void)SetStdHandle(STD_INPUT_HANDLE, old_in);
    (void)SetStdHandle(STD_OUTPUT_HANDLE, old_out);
    (void)SetStdHandle(STD_ERROR_HANDLE, old_err);
    CloseHandle(cap);
    if (cap_err != nullptr) {
        CloseHandle(cap_err);
    }
    if (nul != INVALID_HANDLE_VALUE) {
        CloseHandle(nul);
    }
    g.out = strip_cr(read_file(cap_path));
    std::error_code ec;
    fs::remove(cap_path, ec);
    return g;
}

std::size_t refusals_naming(const GuestRunFacts& f, std::string_view function) {
    std::size_t n = 0;
    for (const auto& r : f.refusals) {
        if (r.function == function) {
            ++n;
        }
    }
    return n;
}

// The guest ran to its end with every check passed.
void expect_all_ok(const GuestRun& g) {
    ASSERT_TRUE(g.loaded) << g.load_error;
    EXPECT_EQ(g.letter, L'Z');
    EXPECT_TRUE(g.same_letter_again) << "mounting the same directory again must return the same letter";
    EXPECT_NE(g.out.find("DRIVE Z\n"), std::string::npos) << g.out;
    EXPECT_EQ(g.out.find("FAIL "), std::string::npos) << g.out;
    EXPECT_NE(g.out.find("DONE fails=0\n"), std::string::npos) << g.out;
    // main returned: the C runtime ends the process through exit() (ExitRequested).
    EXPECT_TRUE(g.status.reason == GuestExitReason::ExitRequested || g.status.reason == GuestExitReason::ReturnedFromEntry)
        << g.out;
    EXPECT_FALSE(g.status.fault.has_value()) << g.out;
    EXPECT_EQ(g.status.exit_code, 0u) << g.out;
    EXPECT_FALSE(g.status.quarantined);
}

// No host path of the mounted directory or the package ever reaches the guest's output.
void expect_no_host_path(const GuestRun& g, const fs::path& mount_dir) {
    const auto lower = [](std::string s) {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
    };
    const std::string out = lower(g.out);
    EXPECT_EQ(out.find(lower(mount_dir.filename().string())), std::string::npos) << g.out;
    EXPECT_EQ(out.find(lower(fs::temp_directory_path().string())), std::string::npos) << g.out;
    EXPECT_EQ(out.find(lower(kPackageDir.filename().string())), std::string::npos) << g.out;
}

std::set<std::string> package_tree() {
    return tree(kPackageDir);
}

// ---- The API -------------------------------------------------------------------------------------------------

std::unique_ptr<GuestProcess> created(std::wstring package_letter = L"G:\\") {
    GuestProcessConfig cfg{};
    cfg.host_package_root = kPackageDir;
    cfg.exe_relative_path = kExe;
    cfg.guest_package_root = std::move(package_letter);
    auto gp = GuestProcess::create(std::move(cfg));
    return gp.has_value() ? std::move(*gp) : nullptr;
}

TEST(M11WritableDrive, MountGivesZAndTheSameLetterForTheSameDirectory) {
    TempDir dir{"api"};
    auto gp = created();
    ASSERT_NE(gp, nullptr);
    auto a = gp->mount_writable_drive(dir.path());
    ASSERT_TRUE(a.has_value()) << a.error().message;
    EXPECT_EQ(*a, L'Z');
    auto b = gp->mount_writable_drive(dir.path() / ".");
    ASSERT_TRUE(b.has_value()) << b.error().message;
    EXPECT_EQ(*b, L'Z');
    TempDir other{"api2"};
    auto c = gp->mount_writable_drive(other.path());
    ASSERT_FALSE(c.has_value());
    EXPECT_EQ(c.error().category, pz::core::ErrorCategory::InvalidState);
    gp->teardown();
    EXPECT_FALSE(gp->mount_writable_drive(dir.path()).has_value()) << "the mount ends with the guest process";
}

TEST(M11WritableDrive, MountTakesYWhenThePackageIsZ) {
    TempDir dir{"apiy"};
    auto gp = created(L"Z:\\");
    ASSERT_NE(gp, nullptr);
    auto a = gp->mount_writable_drive(dir.path());
    ASSERT_TRUE(a.has_value()) << a.error().message;
    EXPECT_EQ(*a, L'Y');
}

TEST(M11WritableDrive, MountRefusesMissingFilesAndThePackage) {
    TempDir dir{"apibad"};
    auto gp = created();
    ASSERT_NE(gp, nullptr);
    auto missing = gp->mount_writable_drive(dir.path() / "does_not_exist");
    ASSERT_FALSE(missing.has_value());
    EXPECT_EQ(missing.error().category, pz::core::ErrorCategory::InvalidArgument);
    {
        std::ofstream f(dir.path() / "file.txt");
        f << "x";
    }
    auto file = gp->mount_writable_drive(dir.path() / "file.txt");
    ASSERT_FALSE(file.has_value());
    EXPECT_EQ(file.error().category, pz::core::ErrorCategory::InvalidArgument);
    auto empty = gp->mount_writable_drive(fs::path{});
    EXPECT_FALSE(empty.has_value());
    auto package = gp->mount_writable_drive(kPackageDir);
    ASSERT_FALSE(package.has_value());
    EXPECT_EQ(package.error().category, pz::core::ErrorCategory::PermissionDenied);
    auto containing = gp->mount_writable_drive(kPackageDir.parent_path());
    ASSERT_FALSE(containing.has_value());
    EXPECT_EQ(containing.error().category, pz::core::ErrorCategory::PermissionDenied);
    // Nothing was mounted by the refused calls: a valid directory still gets the letter.
    auto ok = gp->mount_writable_drive(dir.path());
    ASSERT_TRUE(ok.has_value()) << ok.error().message;
    EXPECT_EQ(*ok, L'Z');
}

// ---- Guests ----------------------------------------------------------------------------------------------------

TEST(M11WritableDrive, GuestWin32CreatesWritesRenamesEnumeratesAndDeletes) {
    TempDir dir{"win32"};
    const auto package_before = package_tree();
    const GuestRun g = run_guest(dir.path(), {L"win32"});
    expect_all_ok(g);
    expect_no_host_path(g, dir.path());
    EXPECT_NE(g.out.find("ENUM . .. slot2.dat sub tmp.bin \n"), std::string::npos) << g.out;
    // What the guest left on disk: exactly these entries, with this content.
    EXPECT_EQ(describe(tree(dir.path())), describe({"dir2/", "save/", "save/slot2.dat"})) << g.out;
    EXPECT_EQ(read_file(dir.path() / "save" / "slot2.dat"), "hello");
    EXPECT_EQ(describe(package_tree()), describe(package_before)) << "the package must be unchanged";
    EXPECT_EQ(g.facts.refusals_total, 0u) << "nothing the guest did on its drive is a refusal";
}

TEST(M11WritableDrive, GuestCrtCreatesWritesRenamesEnumeratesAndRemoves) {
    TempDir dir{"crt"};
    const GuestRun g = run_guest(dir.path(), {L"crt"});
    expect_all_ok(g);
    expect_no_host_path(g, dir.path());
    EXPECT_NE(g.out.find("CRTENUM g.txt s.txt \n"), std::string::npos) << g.out;
    EXPECT_EQ(describe(tree(dir.path())), describe({"crt/", "crt/g.txt", "crt/s.txt"})) << g.out;
    EXPECT_EQ(read_file(dir.path() / "crt" / "g.txt"), "abcdef");
    EXPECT_EQ(read_file(dir.path() / "crt" / "s.txt"), "stream");
}

TEST(M11WritableDrive, GuestRefusalsStayRefusedAndRecorded) {
    TempDir parent{"refusals"};
    const fs::path mount = parent.path() / "mount";
    fs::create_directories(mount);
    const auto package_before = package_tree();
    const GuestRun g = run_guest(mount, {L"refusals"});
    expect_all_ok(g);
    expect_no_host_path(g, mount);
    // Nothing was created beside the mounted directory, nothing in the package.
    EXPECT_EQ(describe(tree(parent.path())), describe({"mount/", "mount/r/", "mount/r/x.txt"})) << g.out;
    EXPECT_EQ(read_file(mount / "r" / "x.txt"), "x");
    EXPECT_EQ(describe(package_tree()), describe(package_before)) << "the package must be unchanged";
    // Every refusal is recorded (the bounded list keeps the first 64).
    EXPECT_GE(refusals_naming(g.facts, "CreateFileW"), 7u) << "escapes, streams, device names, unsupported flags";
    EXPECT_GE(refusals_naming(g.facts, "MoveFileExW"), 5u) << "renames across drives, delayed, escaping";
    EXPECT_GE(refusals_naming(g.facts, "RemoveDirectoryW"), 1u);
    EXPECT_GE(refusals_naming(g.facts, "DeleteFileW"), 2u);
    EXPECT_GE(refusals_naming(g.facts, "CreateDirectoryW"), 2u);
}

// Removes the junction (never what it points to) before the temporary directory is removed.
struct JunctionGuard {
    fs::path link;
    ~JunctionGuard() {
        const DWORD a = GetFileAttributesW(link.c_str());
        if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
            (void)RemoveDirectoryW(link.c_str());
        }
    }
};

// Creates `link` as a junction to `target` with "mklink /J" (no privilege needed). False when that fails.
bool make_junction(const fs::path& link, const fs::path& target) {
    wchar_t sys[MAX_PATH] = {};
    const UINT n = GetSystemDirectoryW(sys, MAX_PATH);
    if (n == 0u || n >= MAX_PATH) {
        return false;
    }
    const std::wstring cmd_exe = std::wstring{sys} + L"\\cmd.exe";
    std::wstring cmd = L"\"" + cmd_exe + L"\" /c mklink /J \"" + link.wstring() + L"\" \"" + target.wstring() + L"\" >NUL";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(cmd_exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si,
                        &pi)) {
        return false;
    }
    (void)WaitForSingleObject(pi.hProcess, 30000);
    DWORD code = 1;
    (void)GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    const DWORD a = GetFileAttributesW(link.c_str());
    return code == 0u && a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT) != 0u;
}

TEST(M11WritableDrive, GuestCannotLeaveThroughAJunction) {
    TempDir parent{"junction"};
    const fs::path mount = parent.path() / "mount";
    const fs::path outside = parent.path() / "outside";
    fs::create_directories(mount);
    fs::create_directories(outside);
    {
        std::ofstream f(outside / "secret.txt", std::ios::binary);
        f << "secret";
    }
    const JunctionGuard guard{mount / "junc"};  // declared after `parent`: runs first
    if (!make_junction(mount / "junc", outside)) {
        GTEST_SKIP() << "could not create a junction with mklink /J in " << parent.path().string()
                     << " - the junction case is not tested on this machine";
    }
    const GuestRun g = run_guest(mount, {L"junction", L"junc"});
    expect_all_ok(g);
    expect_no_host_path(g, mount);
    EXPECT_EQ(describe(tree(outside)), describe({"secret.txt"})) << g.out;
    EXPECT_EQ(read_file(outside / "secret.txt"), "secret");
    EXPECT_EQ(describe(tree(mount)), describe({"inside.txt", "junc@"})) << g.out;
    EXPECT_GE(refusals_naming(g.facts, "CreateFileW"), 3u);
}

}  // namespace

#else

TEST(M11WritableDrive, NotBuilt) {
    GTEST_SKIP() << "PZ_M11_WRITABLE_DIR is not defined (MSVC payload build only)";
}

#endif
