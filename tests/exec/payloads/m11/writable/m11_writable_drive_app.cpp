// SPDX-License-Identifier: GPL-3.0-or-later
// Writable mounted drive probe (GuestProcessServices::mount_writable_drive). A stock /MD console guest; the
// embedder mounts one host directory before the guest starts. The guest finds that drive itself (the drive
// GetLogicalDrives reports besides its package drive G:) and works on it.
//
//   m11_writable_drive_app win32            directories and files through KERNEL32: create, write, read back,
//                                           append, truncate, attributes, rename, enumerate, delete
//   m11_writable_drive_app crt              the same through the C and C++ runtime (fopen / fwrite / fread /
//                                           rename / remove / _wmkdir / _findfirst / _stat / fstreams)
//   m11_writable_drive_app refusals         what stays refused: escapes, streams, device names, renames across
//                                           drives, writes on the package drive, unsupported flags
//   m11_writable_drive_app junction <name>  <name> is a junction in the mounted directory that points outside it:
//                                           nothing reaches through it
//
// Every check prints "OK <step>" or "FAIL <step> ..."; the last line is "DONE fails=<n>" and the exit code is n.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <io.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <direct.h>
#include <fstream>
#include <string>
#include <vector>

namespace {

int g_fails = 0;
std::wstring g_drive;  // "Z:"

void check(bool ok, const char* step, DWORD err = 0) {
    if (ok) {
        std::printf("OK %s\n", step);
    } else {
        ++g_fails;
        std::printf("FAIL %s err=%lu\n", step, static_cast<unsigned long>(err));
    }
}

std::wstring on(const wchar_t* rest) {
    return g_drive + rest;
}

std::string on_a(const char* rest) {
    std::string s;
    for (const wchar_t c : g_drive) {
        s.push_back(static_cast<char>(c));
    }
    return s + rest;
}

// The drive besides the package drive G:.
bool find_drive() {
    const DWORD drives = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if ((drives & (1u << i)) != 0u && i != ('G' - 'A')) {
            g_drive.assign(1, static_cast<wchar_t>(L'A' + i));
            g_drive.push_back(L':');
            std::printf("DRIVE %c\n", static_cast<char>('A' + i));
            return true;
        }
    }
    std::printf("DRIVE none (GetLogicalDrives=0x%lX)\n", static_cast<unsigned long>(drives));
    return false;
}

bool write_new(const std::wstring& path, DWORD disposition, const char* text) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD n = 0;
    const BOOL ok = WriteFile(h, text, static_cast<DWORD>(std::strlen(text)), &n, nullptr);
    CloseHandle(h);
    return ok && n == std::strlen(text);
}

std::string read_all(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return "<open failed " + std::to_string(GetLastError()) + ">";
    }
    std::string s;
    char buf[256];
    DWORD n = 0;
    while (ReadFile(h, buf, sizeof(buf), &n, nullptr) && n != 0) {
        s.append(buf, n);
    }
    CloseHandle(h);
    return s;
}

// The call failed with exactly `want`.
bool failed_with(bool failed, DWORD want, DWORD* got) {
    *got = GetLastError();
    return failed && *got == want;
}

void run_win32() {
    DWORD e = 0;
    check(CreateDirectoryW(on(L"\\save").c_str(), nullptr) != FALSE, "mkdir", GetLastError());
    check(failed_with(CreateDirectoryW(on(L"\\save").c_str(), nullptr) == FALSE, ERROR_ALREADY_EXISTS, &e),
          "mkdir_again_already_exists", e);
    check(write_new(on(L"\\save\\slot1.dat"), CREATE_NEW, "hello"), "create_new_write", GetLastError());
    {
        HANDLE h = CreateFileW(on(L"\\save\\slot1.dat").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
        check(failed_with(h == INVALID_HANDLE_VALUE, ERROR_FILE_EXISTS, &e), "create_new_existing_file_exists", e);
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
        }
    }
    check(read_all(on(L"\\save\\slot1.dat")) == "hello", "read_back");
    {
        HANDLE h = CreateFileW(on(L"\\save\\slot1.dat").c_str(), FILE_APPEND_DATA | SYNCHRONIZE, 0, nullptr, OPEN_EXISTING,
                               0, nullptr);
        DWORD n = 0;
        check(h != INVALID_HANDLE_VALUE && WriteFile(h, " world", 6, &n, nullptr) && n == 6, "append", GetLastError());
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
        }
    }
    check(read_all(on(L"\\save\\slot1.dat")) == "hello world", "read_back_appended");
    {
        HANDLE h = CreateFileW(on(L"\\save\\slot1.dat").c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, 0,
                               nullptr);
        check(h != INVALID_HANDLE_VALUE && GetLastError() == ERROR_ALREADY_EXISTS, "open_always_existing", GetLastError());
        LARGE_INTEGER size{};
        check(h != INVALID_HANDLE_VALUE && GetFileSizeEx(h, &size) && size.QuadPart == 11, "size_11", GetLastError());
        LARGE_INTEGER to{};
        to.QuadPart = 5;
        check(h != INVALID_HANDLE_VALUE && SetFilePointerEx(h, to, nullptr, FILE_BEGIN) && SetEndOfFile(h),
              "truncate_set_end_of_file", GetLastError());
        check(h != INVALID_HANDLE_VALUE && FlushFileBuffers(h), "flush", GetLastError());
        check(h != INVALID_HANDLE_VALUE && GetFileSizeEx(h, &size) && size.QuadPart == 5, "size_5", GetLastError());
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
        }
    }
    check(write_new(on(L"\\save\\tmp.bin"), CREATE_ALWAYS, "xyz"), "create_always", GetLastError());
    {
        HANDLE h = CreateFileW(on(L"\\save\\tmp.bin").c_str(), GENERIC_WRITE, 0, nullptr, TRUNCATE_EXISTING, 0, nullptr);
        LARGE_INTEGER size{};
        size.QuadPart = -1;
        check(h != INVALID_HANDLE_VALUE && GetFileSizeEx(h, &size) && size.QuadPart == 0, "truncate_existing",
              GetLastError());
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
        }
    }
    {
        HANDLE h = CreateFileW(on(L"\\save\\missing.dat").c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        check(failed_with(h == INVALID_HANDLE_VALUE, ERROR_FILE_NOT_FOUND, &e), "missing_file_not_found", e);
        h = CreateFileW(on(L"\\nodir\\x.dat").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        check(failed_with(h == INVALID_HANDLE_VALUE, ERROR_PATH_NOT_FOUND, &e), "missing_dir_path_not_found", e);
    }
    const DWORD dir_attr = GetFileAttributesW(on(L"\\save").c_str());
    check(dir_attr != INVALID_FILE_ATTRIBUTES && (dir_attr & FILE_ATTRIBUTE_DIRECTORY) != 0u, "attributes_directory",
          GetLastError());
    check(SetFileAttributesW(on(L"\\save\\slot1.dat").c_str(), FILE_ATTRIBUTE_READONLY) != FALSE, "set_readonly",
          GetLastError());
    const DWORD file_attr = GetFileAttributesW(on(L"\\save\\slot1.dat").c_str());
    check(file_attr != INVALID_FILE_ATTRIBUTES && (file_attr & FILE_ATTRIBUTE_READONLY) != 0u, "attributes_readonly");
    check(failed_with(DeleteFileW(on(L"\\save\\slot1.dat").c_str()) == FALSE, ERROR_ACCESS_DENIED, &e),
          "delete_readonly_denied", e);
    check(SetFileAttributesW(on(L"\\save\\slot1.dat").c_str(), FILE_ATTRIBUTE_NORMAL) != FALSE, "clear_readonly",
          GetLastError());
    check(MoveFileExW(on(L"\\save\\slot1.dat").c_str(), on(L"\\save\\slot2.dat").c_str(), 0) != FALSE, "rename",
          GetLastError());
    check(failed_with(GetFileAttributesW(on(L"\\save\\slot1.dat").c_str()) == INVALID_FILE_ATTRIBUTES,
                      ERROR_FILE_NOT_FOUND, &e),
          "old_name_gone", e);
    check(read_all(on(L"\\save\\slot2.dat")) == "hello", "read_renamed");
    check(write_new(on(L"\\save\\other.dat"), CREATE_NEW, "other"), "create_other");
    check(MoveFileExW(on(L"\\save\\other.dat").c_str(), on(L"\\save\\tmp.bin").c_str(), MOVEFILE_REPLACE_EXISTING) != FALSE,
          "rename_replace_existing", GetLastError());
    check(read_all(on(L"\\save\\tmp.bin")) == "other", "read_replaced");
    check(CreateDirectoryW(on(L"\\save\\sub").c_str(), nullptr) != FALSE, "mkdir_sub", GetLastError());
    check(write_new(on(L"\\save\\sub\\a.txt"), CREATE_NEW, "a"), "create_in_sub");
    {
        std::vector<std::wstring> names;
        WIN32_FIND_DATAW fd{};
        HANDLE f = FindFirstFileW(on(L"\\save\\*").c_str(), &fd);
        check(f != INVALID_HANDLE_VALUE, "find_first", GetLastError());
        if (f != INVALID_HANDLE_VALUE) {
            do {
                names.emplace_back(fd.cFileName);
            } while (FindNextFileW(f, &fd));
            check(GetLastError() == ERROR_NO_MORE_FILES, "find_end", GetLastError());
            check(FindClose(f) != FALSE, "find_close", GetLastError());
        }
        std::sort(names.begin(), names.end());
        std::string joined;
        for (const auto& n : names) {
            for (const wchar_t c : n) {
                joined.push_back(static_cast<char>(c));
            }
            joined.push_back(' ');
        }
        std::printf("ENUM %s\n", joined.c_str());
        check(joined == ". .. slot2.dat sub tmp.bin ", "enumerate");
    }
    {
        wchar_t full[MAX_PATH] = {};
        wchar_t* part = nullptr;
        const DWORD n = GetFullPathNameW(on(L"\\save\\sub\\..\\slot2.dat").c_str(), MAX_PATH, full, &part);
        check(n != 0u && on(L"\\save\\slot2.dat") == full && part != nullptr && std::wcscmp(part, L"slot2.dat") == 0,
              "full_path_name");
    }
    check(GetDriveTypeW(on(L"\\").c_str()) == DRIVE_FIXED, "drive_type_fixed");
    {
        ULARGE_INTEGER avail{};
        ULARGE_INTEGER total{};
        ULARGE_INTEGER free_bytes{};
        check(GetDiskFreeSpaceExW(on(L"\\").c_str(), &avail, &total, &free_bytes) != FALSE && total.QuadPart > 0u,
              "disk_free_space", GetLastError());
    }
    check(DeleteFileW(on(L"\\save\\sub\\a.txt").c_str()) != FALSE, "delete_file", GetLastError());
    check(RemoveDirectoryW(on(L"\\save\\sub").c_str()) != FALSE, "remove_directory", GetLastError());
    check(DeleteFileW(on(L"\\save\\tmp.bin").c_str()) != FALSE, "delete_second_file", GetLastError());
    check(CreateDirectoryW(on(L"\\dir1").c_str(), nullptr) != FALSE, "mkdir_dir1", GetLastError());
    check(MoveFileExW(on(L"\\dir1").c_str(), on(L"\\dir2").c_str(), 0) != FALSE, "rename_directory", GetLastError());
}

void run_crt() {
    check(_wmkdir(on(L"\\crt").c_str()) == 0, "crt_mkdir", static_cast<DWORD>(errno));
    {
        FILE* f = std::fopen(on_a("\\crt\\f.txt").c_str(), "wb");
        check(f != nullptr && std::fwrite("abc", 1, 3, f) == 3u && std::fclose(f) == 0, "crt_fopen_write",
              static_cast<DWORD>(errno));
    }
    {
        FILE* f = std::fopen(on_a("\\crt\\f.txt").c_str(), "ab");
        check(f != nullptr && std::fwrite("def", 1, 3, f) == 3u && std::fclose(f) == 0, "crt_append",
              static_cast<DWORD>(errno));
    }
    {
        FILE* f = std::fopen(on_a("\\crt\\f.txt").c_str(), "rb");
        char buf[16] = {};
        const std::size_t n = (f != nullptr) ? std::fread(buf, 1, sizeof(buf), f) : 0u;
        if (f != nullptr) {
            std::fclose(f);
        }
        check(n == 6u && std::memcmp(buf, "abcdef", 6) == 0, "crt_read_back");
    }
    check(std::rename(on_a("\\crt\\f.txt").c_str(), on_a("\\crt\\g.txt").c_str()) == 0, "crt_rename",
          static_cast<DWORD>(errno));
    {
        struct _stat64 st{};
        check(_stat64(on_a("\\crt\\g.txt").c_str(), &st) == 0 && st.st_size == 6, "crt_stat", static_cast<DWORD>(errno));
    }
    {
        FILE* f = std::fopen(on_a("\\crt\\h.txt").c_str(), "w");
        check(f != nullptr && std::fputs("zzz", f) >= 0 && std::fclose(f) == 0, "crt_create_second");
        check(std::remove(on_a("\\crt\\h.txt").c_str()) == 0, "crt_remove", static_cast<DWORD>(errno));
        check(std::fopen(on_a("\\crt\\h.txt").c_str(), "r") == nullptr && errno == ENOENT, "crt_removed_gone");
    }
    {
        std::ofstream out(on(L"\\crt\\s.txt"), std::ios::binary);
        out << "stream";
        out.close();
        check(!out.fail(), "cpp_ofstream");
        std::ifstream in(on(L"\\crt\\s.txt"), std::ios::binary);
        std::string s;
        in >> s;
        check(s == "stream", "cpp_ifstream");
    }
    {
        __finddata64_t fd{};
        std::vector<std::string> names;
        const intptr_t h = _findfirst64(on_a("\\crt\\*.txt").c_str(), &fd);
        check(h != -1, "crt_findfirst", static_cast<DWORD>(errno));
        if (h != -1) {
            do {
                names.emplace_back(fd.name);
            } while (_findnext64(h, &fd) == 0);
            _findclose(h);
        }
        std::sort(names.begin(), names.end());
        std::string joined;
        for (const auto& n : names) {
            joined += n + " ";
        }
        std::printf("CRTENUM %s\n", joined.c_str());
        check(joined == "g.txt s.txt ", "crt_enumerate");
    }
}

void expect_refused(bool failed, DWORD want, const char* step) {
    const DWORD e = GetLastError();
    check(failed && e == want, step, e);
}

void run_refusals() {
    check(CreateDirectoryW(on(L"\\r").c_str(), nullptr) != FALSE, "setup_mkdir", GetLastError());
    check(write_new(on(L"\\r\\x.txt"), CREATE_NEW, "x"), "setup_file", GetLastError());
    const auto create = [](const std::wstring& p, DWORD flags = FILE_ATTRIBUTE_NORMAL) {
        HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, flags, nullptr);
        const DWORD e = GetLastError();
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
            SetLastError(0);
            return false;
        }
        SetLastError(e);
        return true;
    };
    expect_refused(create(on(L"\\..\\escape.txt")), ERROR_ACCESS_DENIED, "escape_parent");
    expect_refused(create(on(L"\\r\\..\\..\\escape.txt")), ERROR_ACCESS_DENIED, "escape_parent_nested");
    expect_refused(create(on(L"\\r\\x.txt:ads")), ERROR_ACCESS_DENIED, "stream_name");
    expect_refused(create(on(L"\\r\\x.txt:ads:$DATA")), ERROR_ACCESS_DENIED, "stream_name_typed");
    expect_refused(create(on(L"\\con")), ERROR_ACCESS_DENIED, "device_con");
    expect_refused(create(on(L"\\r\\nul")), ERROR_ACCESS_DENIED, "device_nul");
    expect_refused(create(on(L"\\aux.txt")), ERROR_ACCESS_DENIED, "device_aux_ext");
    expect_refused(create(L"\\\\?\\" + on(L"\\r\\y.txt")), ERROR_ACCESS_DENIED, "device_prefix");
    expect_refused(create(on(L"\\r\\p.txt"), FILE_FLAG_POSIX_SEMANTICS), ERROR_INVALID_PARAMETER, "unsupported_flag");
    expect_refused(MoveFileExW(on(L"\\r\\x.txt").c_str(), L"G:\\x.txt", 0) == FALSE, ERROR_ACCESS_DENIED,
                   "rename_to_package");
    expect_refused(MoveFileExW(L"G:\\m11_writable_drive_app.exe", on(L"\\app.exe").c_str(), 0) == FALSE,
                   ERROR_ACCESS_DENIED, "rename_from_package");
    expect_refused(MoveFileExW(on(L"\\r\\x.txt").c_str(), L"x2.txt", 0) == FALSE, ERROR_ACCESS_DENIED,
                   "rename_to_relative_package");
    expect_refused(MoveFileExW(on(L"\\r\\x.txt").c_str(), on(L"\\r\\later.txt").c_str(), MOVEFILE_DELAY_UNTIL_REBOOT) ==
                       FALSE,
                   ERROR_ACCESS_DENIED, "rename_delayed");
    expect_refused(MoveFileExW(on(L"\\r\\x.txt").c_str(), on(L"\\..\\out.txt").c_str(), 0) == FALSE, ERROR_ACCESS_DENIED,
                   "rename_escape");
    expect_refused(RemoveDirectoryW(on(L"\\").c_str()) == FALSE, ERROR_ACCESS_DENIED, "remove_root");
    expect_refused(DeleteFileW(on(L"\\..\\x.txt").c_str()) == FALSE, ERROR_ACCESS_DENIED, "delete_escape");
    expect_refused(CreateDirectoryW(on(L"\\r\\..\\..\\outdir").c_str(), nullptr) == FALSE, ERROR_ACCESS_DENIED,
                   "mkdir_escape");
    expect_refused(GetFileAttributesW(on(L"\\..").c_str()) == INVALID_FILE_ATTRIBUTES, ERROR_ACCESS_DENIED,
                   "query_escape");
    // The package drive stays read-only.
    expect_refused(create(L"G:\\pkg_write.txt"), ERROR_ACCESS_DENIED, "package_create_refused");
    expect_refused(CreateDirectoryW(L"G:\\pkgdir", nullptr) == FALSE, ERROR_ACCESS_DENIED, "package_mkdir_refused");
    expect_refused(DeleteFileW(L"G:\\m11_writable_drive_app.exe") == FALSE, ERROR_ACCESS_DENIED, "package_delete_refused");
    expect_refused(create(L"Q:\\other.txt"), ERROR_ACCESS_DENIED, "other_drive_refused");
    check(std::rename(on_a("\\r\\x.txt").c_str(), "G:\\x.txt") != 0, "crt_rename_to_package_refused");
    check(std::fopen("G:\\crt_pkg.txt", "w") == nullptr, "crt_package_write_refused");
    check(read_all(on(L"\\r\\x.txt")) == "x", "file_still_there");
}

void run_junction(const wchar_t* name) {
    const std::wstring j = on(L"\\") + name;
    HANDLE h = CreateFileW((j + L"\\secret.txt").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    expect_refused(h == INVALID_HANDLE_VALUE, ERROR_ACCESS_DENIED, "junction_read");
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
    }
    h = CreateFileW((j + L"\\new.txt").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
    expect_refused(h == INVALID_HANDLE_VALUE, ERROR_ACCESS_DENIED, "junction_create");
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
    }
    h = CreateFileW(j.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    expect_refused(h == INVALID_HANDLE_VALUE, ERROR_ACCESS_DENIED, "junction_open_itself");
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
    }
    expect_refused(GetFileAttributesW((j + L"\\secret.txt").c_str()) == INVALID_FILE_ATTRIBUTES, ERROR_ACCESS_DENIED,
                   "junction_query");
    WIN32_FIND_DATAW fd{};
    HANDLE f = FindFirstFileW((j + L"\\*").c_str(), &fd);
    expect_refused(f == INVALID_HANDLE_VALUE, ERROR_ACCESS_DENIED, "junction_enumerate");
    if (f != INVALID_HANDLE_VALUE) {
        FindClose(f);
    }
    expect_refused(DeleteFileW((j + L"\\secret.txt").c_str()) == FALSE, ERROR_ACCESS_DENIED, "junction_delete");
    expect_refused(CreateDirectoryW((j + L"\\d").c_str(), nullptr) == FALSE, ERROR_ACCESS_DENIED, "junction_mkdir");
    expect_refused(RemoveDirectoryW(j.c_str()) == FALSE, ERROR_ACCESS_DENIED, "junction_remove_itself");
    expect_refused(MoveFileExW(j.c_str(), on(L"\\moved").c_str(), 0) == FALSE, ERROR_ACCESS_DENIED, "junction_rename");
    check(write_new(on(L"\\inside.txt"), CREATE_NEW, "inside"), "inside_file");
    expect_refused(MoveFileExW(on(L"\\inside.txt").c_str(), (j + L"\\inside.txt").c_str(), 0) == FALSE,
                   ERROR_ACCESS_DENIED, "rename_into_junction");
    std::string crt_path = on_a("\\");
    for (const wchar_t* c = name; *c != L'\0'; ++c) {
        crt_path.push_back(static_cast<char>(*c));
    }
    crt_path += "\\crt.txt";
    check(std::fopen(crt_path.c_str(), "w") == nullptr, "crt_write_through_junction_refused");
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 2 || !find_drive()) {
        std::printf("DONE fails=1\n");
        return 1;
    }
    const std::wstring mode = argv[1];
    if (mode == L"win32") {
        run_win32();
    } else if (mode == L"crt") {
        run_crt();
    } else if (mode == L"refusals") {
        run_refusals();
    } else if (mode == L"junction" && argc >= 3) {
        run_junction(argv[2]);
    } else {
        check(false, "unknown_mode");
    }
    std::printf("DONE fails=%d\n", g_fails);
    std::fflush(stdout);
    return g_fails;
}
