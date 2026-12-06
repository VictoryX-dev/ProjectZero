// SPDX-License-Identifier: GPL-3.0-or-later
// Milestone 11-A WP-E2 regression guest: an ordinary MSVC /MD console program (no Project Zero
// headers). Each mode exercises one ADR-061 finding; pz_m11_abi_tests runs the modes natively and
// through pz_m11_guest_runner (or in-process) and compares the results.
//
// The same source is built twice: m11_e2_probe_app.exe (default 1 MiB stack reserve) and
// m11_e2_bigstack_app.exe (linked with /STACK:67108864).
//
// Rules for conformance guests: no thread_local and no function-local statics with non-trivial
// constructors.
//
// Modes (argv[1]):
//   hello                         printf + std::cout + puts, exit 0 (the "second guest")
//   setvbuf                       stdout/stderr fully buffered in buffers inside this image (F1)
//   setmode                       stdout switched to _O_U16TEXT and left so (F4)
//   fileno                        descriptor numbers of the std streams and of new files (F2)
//   badfd                         EBADF/invalid-parameter behaviour of unknown descriptors (F2)
//   handles <max>                 _open_osfhandle/_write on every handle value 4..max, then
//                                 _close on 3..8191 (F2; never run natively)
//   perror                        perror/_wperror/puts/putchar/fflush(NULL) (F10)
//   stdin                         getchar/getwchar/gets_s/std::cin on the guest's stdin (guest only)
//   sehfilter                     signal(SIGSEGV) handler reached through _seh_filter_exe (F10)
//   onexit                        _initialize/_register/_execute_onexit_table ordering (F10)
//   cout                          guest std::cout state: hex, imbue of a guest facet, cerr/clog
//   strdup                        _strdup/_wcsdup/_mbsdup/_Getdays/... freed with free (item 4)
//   dfree | wild | alignedfree    heap corruption ends the process with 0xC0000374 (F9, F11)
//   alignedmismatch               _aligned_free of a malloc block (F9; guest only)
//   alignedcycle                  aligned and plain blocks interleaved, exit 0 (F11)
//   stack <mib>                   main-thread recursion using <mib> MiB of stack (F5)
//   thread <api> <mib> <reserve> <flag>
//                                 recursion of <mib> MiB on a thread made by <api>
//                                 (create|beginex|begin) with stack size <reserve> MiB (or "huge"
//                                 = 2^46 bytes), <flag> 1 = STACK_SIZE_PARAM_IS_A_RESERVATION (F5)
//   devices                       fopen of DOS device names (F15; guest only)
//   reallocstress                 four threads realloc/free their own blocks concurrently (F16)
//   fsquery                       _waccess/_wstat64/GetFileAttributesW of an existing file, a missing
//                                 file and a file in a missing directory, all next to the EXE
//   audited                       _dup2 and std::wcout (F10; both rejected by the retired forwarding
//                                 provider, both from the guest's private runtime now)

#include <Windows.h>
#include <corecrt_startup.h>
#include <fcntl.h>
#include <io.h>
#include <locale.h>
#include <malloc.h>
#include <mbstring.h>
#include <process.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <iostream>
#include <locale>
#include <string>

namespace {

// ---- shared helpers ---------------------------------------------------------------------------------

int g_iph_calls = 0;

void __cdecl counting_iph(const wchar_t*, const wchar_t*, const wchar_t*, unsigned, std::uintptr_t) {
    ++g_iph_calls;
}

char g_stdout_buf[512];
char g_stderr_buf[512];
char g_wild[64];

// ---- hello ------------------------------------------------------------------------------------------

int mode_hello() {
    std::printf("E2_HELLO printf\n");
    std::cout << "E2_HELLO cout " << 42 << std::endl;
    std::puts("E2_HELLO puts");
    return 0;
}

// ---- F1: setvbuf with buffers inside this image ------------------------------------------------------

int mode_setvbuf() {
    if (std::setvbuf(stdout, g_stdout_buf, _IOFBF, sizeof(g_stdout_buf)) != 0) {
        return 90;
    }
    if (std::setvbuf(stderr, g_stderr_buf, _IOFBF, sizeof(g_stderr_buf)) != 0) {
        return 91;
    }
    std::printf("E2_SETVBUF stdout\n");
    std::fprintf(stderr, "E2_SETVBUF stderr\n");
    std::fflush(stderr);
    std::printf("E2_SETVBUF end\n");
    return 0;  // stdout is flushed by exit, from the buffer above
}

// ---- F4: _setmode left changed ------------------------------------------------------------------------

int mode_setmode() {
    std::printf("E2_SETMODE narrow\n");
    std::fflush(stdout);
    if (_setmode(_fileno(stdout), _O_U16TEXT) == -1) {
        return 92;
    }
    std::wprintf(L"E2_SETMODE wide\n");
    return 0;
}

// ---- F2: descriptor numbering ------------------------------------------------------------------------

int mode_fileno() {
    FILE* const f = std::fopen("m11_console_asset.txt", "rb");
    FILE* const g = std::fopen("m11_console_asset.txt", "rb");
    const int ff = (f != nullptr) ? _fileno(f) : -100;
    const int fg = (g != nullptr) ? _fileno(g) : -100;
    if (f != nullptr) {
        std::fclose(f);
    }
    const int fd = _open("m11_console_asset.txt", _O_RDONLY | _O_BINARY);
    const int dupd = (fd >= 0) ? _dup(fd) : -100;
    const HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    const HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
    std::printf("E2_FILENO in=%d out=%d err=%d first=%d second=%d reopen=%d dup=%d\n", _fileno(stdin),
                _fileno(stdout), _fileno(stderr), ff, fg, fd, dupd);
    const HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    std::printf("E2_OSFHANDLE in_is_std=%d out_is_std=%d err_is_std=%d isatty_out=%d\n",
                _get_osfhandle(0) == reinterpret_cast<std::intptr_t>(in) ? 1 : 0,
                _get_osfhandle(1) == reinterpret_cast<std::intptr_t>(out) ? 1 : 0,
                _get_osfhandle(2) == reinterpret_cast<std::intptr_t>(err) ? 1 : 0, _isatty(1));
    if (g != nullptr) {
        std::fclose(g);
    }
    if (dupd >= 0) {
        _close(dupd);
    }
    if (fd >= 0) {
        _close(fd);
    }
    return 0;
}

int mode_badfd() {
    _set_invalid_parameter_handler(&counting_iph);
    char c = 'x';
    errno = 0;
    const int w = _write(77, &c, 1);
    const int ew = errno;
    errno = 0;
    const long long oh = static_cast<long long>(_get_osfhandle(77));
    const int eoh = errno;
    errno = 0;
    const int cl = _close(77);
    const int ecl = errno;
    errno = 0;
    const int r = _read(1000, &c, 1);
    const int er = errno;
    const int calls_before_silent = g_iph_calls;
    errno = 0;
    const int wm2 = _write(-2, &c, 1);
    const int ewm2 = errno;
    errno = 0;
    const int at50 = _isatty(50);
    const int eat50 = errno;
    const int silent_calls = g_iph_calls - calls_before_silent;
    errno = 0;
    const int fnull = _fileno(nullptr);
    const int efnull = errno;
    std::printf("E2_BADFD write=%d/%d osf=%lld/%d close=%d/%d read=%d/%d\n", w, ew, oh, eoh, cl, ecl, r, er);
    std::printf("E2_BADFD write-2=%d/%d isatty50=%d/%d silent_calls=%d fileno_null=%d/%d calls=%d\n", wm2,
                ewm2, at50, eat50, silent_calls, fnull, efnull, g_iph_calls);
    return 0;
}

int mode_handles(unsigned long long max_handle) {
    _set_invalid_parameter_handler(&counting_iph);
    int admitted = 0;
    int wrote = 0;
    for (unsigned long long h = 4u; h <= max_handle; h += 4u) {
        const int fd = _open_osfhandle(static_cast<std::intptr_t>(h), _O_BINARY);
        if (fd != -1) {
            ++admitted;
            if (_write(fd, "GUEST-WROTE-HERE", 16u) == 16) {
                ++wrote;
            }
        }
    }
    int closed = 0;
    for (int n = 3; n < 8192; ++n) {
        if (_close(n) == 0) {
            ++closed;
        }
    }
    std::printf("\nE2_HANDLES admitted=%d wrote=%d closed=%d fileno=%d\n", admitted, wrote, closed,
                _fileno(stdout));
    return (_fileno(stdout) == 1 && closed == admitted) ? 0 : 1;
}

// ---- F10: implicit standard streams ---------------------------------------------------------------------

int mode_perror() {
    std::puts("E2_PUTS before");
    std::fflush(stdout);
    errno = ENOENT;
    std::perror("E2_PERROR");
    errno = EACCES;
    _wperror(L"E2_WPERROR");
    std::putchar('P');
    std::putchar('\n');
    std::printf("E2_PRINTF buffered\n");
    std::fflush(nullptr);  // flushes this program's streams before the next stderr write
    std::fputs("E2_FPUTS stderr\n", stderr);
    return 0;
}

// Guest only: a native child without a standard input handle reads its (hidden) console instead.
int mode_stdin() {
    const int c = std::getchar();
    const wint_t wc = std::getwchar();
    char line[16] = {};
    const char* const g = gets_s(line, sizeof(line));
    int x = 0;
    const bool cin_ok = static_cast<bool>(std::cin >> x);
    std::printf("E2_STDIN getchar=%d getwchar=%d gets=%s eof=%d cin=%s fileno=%d\n", c, static_cast<int>(wc),
                g == nullptr ? "null" : "line", std::feof(stdin) != 0 ? 1 : 0, cin_ok ? "ok" : "fail",
                _fileno(stdin));
    return 0;
}

void __cdecl on_segv(int sig) {
    std::printf("E2_SIGSEGV handled sig=%d\n", sig);
    std::fflush(stdout);
    std::exit(7);
}

int mode_sehfilter() {
    if (signal(SIGSEGV, &on_segv) == SIG_ERR) {
        return 93;
    }
    std::printf("E2_SEH armed\n");
    std::fflush(stdout);
    int* volatile np = nullptr;
    *np = 1;
    std::printf("E2_SEH not reached\n");
    return 0;
}

_onexit_table_t g_table;

int __cdecl ox_d() {
    std::printf("OX D\n");
    return 0;
}
int __cdecl ox_a() {
    std::printf("OX A\n");
    return 0;
}
int __cdecl ox_b() {
    std::printf("OX B\n");
    return 0;
}
int __cdecl ox_c() {
    std::printf("OX C registers D=%d\n", _register_onexit_function(&g_table, &ox_d));
    return 0;
}

int mode_onexit() {
    const int i = _initialize_onexit_table(&g_table);
    const int ra = _register_onexit_function(&g_table, &ox_a);
    const int rb = _register_onexit_function(&g_table, &ox_b);
    const int rc = _register_onexit_function(&g_table, &ox_c);
    std::printf("E2_ONEXIT init=%d reg=%d%d%d\n", i, ra, rb, rc);
    const int e1 = _execute_onexit_table(&g_table);
    const int e2 = _execute_onexit_table(&g_table);  // empty now
    std::printf("E2_ONEXIT execute=%d again=%d\n", e1, e2);
    return 0;
}

// ---- ADR-061 item 2: guest-owned C++ standard streams ---------------------------------------------------

class GroupPunct final : public std::numpunct<char> {
protected:
    char do_thousands_sep() const override { return '.'; }
    std::string do_grouping() const override { return "\3"; }
};

int mode_cout() {
    std::cout << "E2_COUT hex " << std::hex << 255 << '\n';
    std::cout.imbue(std::locale(std::locale::classic(), new GroupPunct));
    std::cout << "E2_COUT grouped " << std::dec << 1234567 << '\n';
    std::cerr << "E2_CERR unitbuf\n";
    std::clog << "E2_CLOG line\n";
    std::cout << std::hex << std::showbase;  // left set at exit
    std::cout << "E2_COUT end " << 255 << '\n';
    return 0;
}

// ---- ADR-061 item 4: allocations returned by the runtime ------------------------------------------------

int mode_strdup() {
    char* const s = _strdup("abc");
    wchar_t* const w = _wcsdup(L"wide");
    unsigned char* const m = _mbsdup(reinterpret_cast<const unsigned char*>("mb"));
    if (s == nullptr || w == nullptr || m == nullptr) {
        return 94;
    }
    std::printf("E2_STRDUP %s %ls %s\n", s, w, reinterpret_cast<const char*>(m));
    std::free(s);
    std::free(w);
    std::free(m);
    char* const days = _Getdays();
    char* const months = _Getmonths();
    void* const names = _Gettnames();
    wchar_t* const wdays = _W_Getdays();
    wchar_t* const wmonths = _W_Getmonths();
    void* const wnames = _W_Gettnames();
    std::printf("E2_GETDAYS %.7s %.7s %d %d %d %d\n", days != nullptr ? days : "(null)",
                months != nullptr ? months : "(null)", names != nullptr ? 1 : 0, wdays != nullptr ? 1 : 0,
                wmonths != nullptr ? 1 : 0, wnames != nullptr ? 1 : 0);
    std::free(days);
    std::free(months);
    std::free(names);
    std::free(wdays);
    std::free(wmonths);
    std::free(wnames);
    return 0;
}

// ---- F9 / F11: heap provenance --------------------------------------------------------------------------

int mode_dfree() {
    void* volatile p = std::malloc(32);
    std::printf("E2_DFREE first\n");
    std::fflush(stdout);
    std::free(p);
    std::free(p);
    std::printf("E2_DFREE survived\n");
    return 0;
}

int mode_wild() {
    char* volatile p = g_wild + 16;
    std::printf("E2_WILD\n");
    std::fflush(stdout);
    std::free(p);
    std::printf("E2_WILD survived\n");
    return 0;
}

int mode_alignedfree() {
    void* volatile p = _aligned_malloc(100, 64);
    std::printf("E2_ALIGNEDFREE\n");
    std::fflush(stdout);
    std::free(p);
    std::printf("E2_ALIGNEDFREE survived\n");
    return 0;
}

int mode_alignedmismatch() {
    void* volatile p = std::malloc(64);
    std::printf("E2_ALIGNEDMISMATCH\n");
    std::fflush(stdout);
    _aligned_free(p);
    std::printf("E2_ALIGNEDMISMATCH survived\n");
    return 0;
}

int mode_alignedcycle() {
    unsigned bad = 0;
    for (int i = 0; i < 2000; ++i) {
        void* const a = _aligned_malloc(64, 64);
        void* const m = std::malloc(160);
        if (a == nullptr || m == nullptr || (reinterpret_cast<std::uintptr_t>(a) & 63u) != 0u) {
            ++bad;
        }
        if (a != nullptr && _aligned_msize(a, 64, 0) != 64u) {
            ++bad;
        }
        _aligned_free(a);
        std::free(m);
        void* r = _aligned_realloc(nullptr, 32, 32);
        r = _aligned_realloc(r, 4096, 32);
        if (r == nullptr || (reinterpret_cast<std::uintptr_t>(r) & 31u) != 0u) {
            ++bad;
        }
        _aligned_free(r);
    }
    std::printf("E2_ALIGNEDCYCLE bad=%u\n", bad);
    return bad == 0u ? 0 : 1;
}

// ---- F16: realloc concurrent with free on other threads ----------------------------------------------------

DWORD WINAPI realloc_worker(void* seed) {
    unsigned s = static_cast<unsigned>(reinterpret_cast<std::uintptr_t>(seed));
    unsigned char* blocks[16] = {};
    DWORD bad = 0;
    for (int i = 0; i < 20000; ++i) {
        s = s * 1103515245u + 12345u;
        const unsigned k = (s >> 16) & 15u;
        const std::size_t n = 16u + ((s >> 4) & 1023u);
        if ((s & 3u) == 0u) {
            std::free(blocks[k]);
            blocks[k] = nullptr;
            continue;
        }
        const bool had = blocks[k] != nullptr;
        auto* const r = static_cast<unsigned char*>(std::realloc(blocks[k], n));
        if (r == nullptr) {
            return 1000u;
        }
        if (had && r[0] != static_cast<unsigned char>(k + 1u)) {
            ++bad;
        }
        std::memset(r, static_cast<int>(k + 1u), n);
        blocks[k] = r;
    }
    for (unsigned char* b : blocks) {
        std::free(b);
    }
    return bad;
}

int mode_reallocstress() {
    HANDLE threads[4] = {};
    for (unsigned i = 0; i < 4u; ++i) {
        threads[i] = CreateThread(nullptr, 0, &realloc_worker,
                                  reinterpret_cast<void*>(static_cast<std::uintptr_t>(i * 7919u + 1u)), 0, nullptr);
        if (threads[i] == nullptr) {
            return 96;
        }
    }
    WaitForMultipleObjects(4, threads, TRUE, INFINITE);
    DWORD total = 0;
    for (HANDLE h : threads) {
        DWORD code = 0;
        GetExitCodeThread(h, &code);
        total += code;
        CloseHandle(h);
    }
    std::printf("E2_REALLOC bad=%lu\n", total);
    return total == 0u ? 0 : 1;
}

// ---- F5: stack reservations -------------------------------------------------------------------------------

constexpr int kFrameBytes = 64 * 1024;

__declspec(noinline) int recurse(int depth) {
    volatile char frame[kFrameBytes];
    frame[0] = static_cast<char>(depth);
    frame[kFrameBytes - 1] = 1;
    if (depth <= 0) {
        return frame[0];
    }
    return recurse(depth - 1) + frame[kFrameBytes - 1];
}

int g_thread_mib = 0;
HANDLE g_thread_done = nullptr;

DWORD WINAPI thread_create_fn(void*) {
    (void)recurse(g_thread_mib * 16);
    return 0;
}

unsigned __stdcall thread_beginex_fn(void*) {
    (void)recurse(g_thread_mib * 16);
    return 0;
}

void __cdecl thread_begin_fn(void*) {
    (void)recurse(g_thread_mib * 16);
    SetEvent(g_thread_done);
}

int mode_stack(int mib) {
    const int r = recurse(mib * 16);
    std::printf("E2_STACK main mib=%d ok r=%d\n", mib, r > 0 ? 1 : 0);
    return 0;
}

int mode_thread(const char* api, int mib, const char* reserve, int flag) {
    g_thread_mib = mib;
    const unsigned long long bytes = (std::strcmp(reserve, "huge") == 0)
                                         ? (1ULL << 46)
                                         : (std::strtoull(reserve, nullptr, 10) << 20);
    const DWORD flags = (flag != 0) ? STACK_SIZE_PARAM_IS_A_RESERVATION : 0u;
    HANDLE h = nullptr;
    errno = 0;
    SetLastError(0);
    if (std::strcmp(api, "create") == 0) {
        h = CreateThread(nullptr, static_cast<SIZE_T>(bytes), &thread_create_fn, nullptr, flags, nullptr);
    } else if (std::strcmp(api, "beginex") == 0) {
        h = reinterpret_cast<HANDLE>(
            _beginthreadex(nullptr, static_cast<unsigned>(bytes), &thread_beginex_fn, nullptr, flags, nullptr));
    } else if (std::strcmp(api, "begin") == 0) {
        g_thread_done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        const std::uintptr_t b = _beginthread(&thread_begin_fn, static_cast<unsigned>(bytes), nullptr);
        if (b == static_cast<std::uintptr_t>(-1)) {
            std::printf("E2_THREAD %s fail err=%lu errno=%d\n", api, GetLastError(), errno);
            return 0;
        }
        WaitForSingleObject(g_thread_done, INFINITE);
        std::printf("E2_THREAD %s mib=%d ok\n", api, mib);
        return 0;
    } else {
        return 95;
    }
    if (h == nullptr) {
        std::printf("E2_THREAD %s fail err=%lu errno=%d\n", api, GetLastError(), errno);
        return 0;
    }
    WaitForSingleObject(h, INFINITE);
    DWORD code = 1;
    GetExitCodeThread(h, &code);
    CloseHandle(h);
    std::printf("E2_THREAD %s mib=%d ok code=%lu\n", api, mib, code);
    return 0;
}

// ---- F15: DOS device names ----------------------------------------------------------------------------------

int mode_devices() {
    const char* const kNames[] = {
        "sub\\NUL", "NUL", "nul.txt", "CON", "aux ", "COM1.log", "lpt9", "conout$", "sub\\com3", "PRN.",
    };
    for (const char* n : kNames) {
        errno = 0;
        FILE* const f = std::fopen(n, "rb");
        std::printf("E2_DEV [%s] %s\n", n, f != nullptr ? "opened" : "refused");
        if (f != nullptr) {
            std::fclose(f);
        }
    }
    FILE* const ok = std::fopen("m11_console_asset.txt", "rb");
    std::printf("E2_DEV control %s\n", ok != nullptr ? "opened" : "refused");
    if (ok != nullptr) {
        std::fclose(ok);
    }
    return 0;
}

// ---- Path queries inside the package ----------------------------------------------------------------------

// Paths are built from the EXE's own directory and never printed, so the output is the same natively and
// as a guest.
int mode_fsquery() {
    wchar_t self[MAX_PATH]{};
    const DWORD n = GetModuleFileNameW(nullptr, self, MAX_PATH);
    if (n == 0u || n >= MAX_PATH) {
        return 97;
    }
    std::wstring dir{self, n};
    const std::size_t cut = dir.find_last_of(L'\\');
    if (cut == std::wstring::npos) {
        return 96;
    }
    dir.resize(cut + 1u);
    const auto probe = [&](const char* label, const wchar_t* leaf) {
        const std::wstring p = dir + leaf;
        errno = 0;
        const int a = _waccess(p.c_str(), 0);
        const int a_errno = errno;
        struct _stat64 st {};
        errno = 0;
        const int s = _wstat64(p.c_str(), &st);
        const int s_errno = errno;
        SetLastError(0u);
        const DWORD attr = GetFileAttributesW(p.c_str());
        const DWORD attr_error = (attr == INVALID_FILE_ATTRIBUTES) ? GetLastError() : 0u;
        std::printf("E2_FS %s access=%d errno=%d stat=%d errno=%d size=%lld attributes=%s error=%lu\n", label, a,
                    (a == 0) ? 0 : a_errno, s, (s == 0) ? 0 : s_errno, (s == 0) ? static_cast<long long>(st.st_size) : -1LL,
                    (attr == INVALID_FILE_ATTRIBUTES) ? "none" : ((attr & FILE_ATTRIBUTE_DIRECTORY) != 0u ? "directory" : "file"),
                    attr_error);
    };
    probe("existing-file", L"m11_console_asset.txt");
    probe("missing-file", L"m11_no_such_file.txt");
    probe("missing-directory", L"m11_no_such_dir\\file.txt");
    return 0;
}

// ---- F10: _dup2 and std::wcout ---------------------------------------------------------------------------

int mode_audited() {
    std::fflush(stdout);
    const int dup = _dup2(_fileno(stdout), 9);
    const int wrote = _write(9, "E2_AUDIT dup2 write\n", 20u);
    const int closed = _close(9);
    std::printf("E2_AUDIT dup2=%d write=%d close=%d\n", dup, wrote, closed);
    std::fflush(stdout);
    std::wcout << L"E2_AUDIT wcout " << 42 << L' ' << 1.5 << std::endl;
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        return 98;
    }
    const char* const mode = argv[1];
    const auto is = [mode](const char* m) { return std::strcmp(mode, m) == 0; };
    if (is("hello")) return mode_hello();
    if (is("setvbuf")) return mode_setvbuf();
    if (is("setmode")) return mode_setmode();
    if (is("fileno")) return mode_fileno();
    if (is("badfd")) return mode_badfd();
    if (is("handles")) return mode_handles(argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 0x2000u);
    if (is("perror")) return mode_perror();
    if (is("sehfilter")) return mode_sehfilter();
    if (is("onexit")) return mode_onexit();
    if (is("cout")) return mode_cout();
    if (is("strdup")) return mode_strdup();
    if (is("dfree")) return mode_dfree();
    if (is("wild")) return mode_wild();
    if (is("alignedfree")) return mode_alignedfree();
    if (is("alignedmismatch")) return mode_alignedmismatch();
    if (is("alignedcycle")) return mode_alignedcycle();
    if (is("stack") && argc > 2) return mode_stack(std::atoi(argv[2]));
    if (is("thread") && argc > 5) return mode_thread(argv[2], std::atoi(argv[3]), argv[4], std::atoi(argv[5]));
    if (is("devices")) return mode_devices();
    if (is("reallocstress")) return mode_reallocstress();
    if (is("fsquery")) return mode_fsquery();
    if (is("stdin")) return mode_stdin();
    if (is("audited")) return mode_audited();
    return 99;
}
