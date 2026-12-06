// SPDX-License-Identifier: GPL-3.0-or-later
// Milestone 11-A WP-D regression guest (D-5, finding W2B-14): an ordinary /MD windowed program
// (zero Project Zero headers, built with /EHs so that C++ exceptions may cross the extern "C"
// DispatchMessageW / SendMessageW frames, as a program relying on that must be) whose window
// procedure raises an exception on one chosen dispatch path. Mode = first command-line token:
//
//   normal                 create a window, show it, process messages until WM_QUIT, return 0
// Kernel-callback paths (natively: the exception never reaches the guest frames above the
// callback; the process ends with STATUS_FATAL_USER_CALLBACK_EXCEPTION 0xC000041D):
//   av-update-paint        access violation in the WM_PAINT that UpdateWindow sends
//   av-loop-paint          access violation in WM_PAINT retrieved by GetMessage and dispatched
//   av-setwindowpos-size   access violation in the WM_SIZE that SetWindowPos sends
//   av-send-in-paint       WM_PAINT (from the queue) sends WM_APP+2; access violation there
//   av-create              access violation in WM_CREATE (during CreateWindowExW)
//   av-loop-paint-uef      as av-loop-paint, with a SetUnhandledExceptionFilter filter that
//                          reports the exception it sees and returns EXCEPTION_CONTINUE_SEARCH
//   av-loop-paint-uef-exit as av-loop-paint, with a filter that calls ExitProcess(0x7701)
//   cxx-loop-paint         C++ exception (int) in WM_PAINT from the queue, try/catch around the
//                          message loop (the catch is never reached; the CRT's own unhandled-
//                          exception filter terminates the process)
//   cxx-loop-paint-uef-exec as cxx-loop-paint, with a filter that reports the exception it sees
//                          and returns EXCEPTION_EXECUTE_HANDLER
// Direct (user-mode) paths (natively: ordinary exception propagation):
//   av-post                access violation in a posted WM_APP, no handler (unhandled fault)
//   av-post-caught         as av-post, __try/__except around the message loop -> returns 62
//   av-send-caught         a posted WM_APP+1 sends WM_APP+2 (same thread); access violation there;
//                          __try/__except around the message loop -> returns 62
//   cxx-post-caught        C++ exception in a posted WM_APP, try/catch around the loop -> 60
//   cxx-send-caught        C++ exception in WM_APP+2 sent from a posted WM_APP+1, try/catch
//                          around the loop -> 60
//
// Before raising an access violation the program writes "pz-fault-fn=<address>" with
// OutputDebugStringA: the faulting instruction lies in that function (a write to address 0xBAD0).
// Returns 50 if the chosen path never raised; 80+ for setup failures.
#include <Windows.h>

#include <cstdio>
#include <cwchar>

namespace {

enum class Path { None, UpdatePaint, LoopPaint, SetWindowPosSize, SendInPaint, Create, Post, SendFromPost };

Path g_path = Path::None;
bool g_cxx = false;
bool g_armed = false;
volatile int* volatile g_target = reinterpret_cast<volatile int*>(static_cast<ULONG_PTR>(0xBAD0));

__declspec(noinline) void fault_here() {
    *g_target = 0x1234;  // Access violation: write of address 0xBAD0.
}

void raise_now() {
    g_armed = false;
    if (g_cxx) {
        throw 7;
    }
    char line[64];
    std::snprintf(line, sizeof(line), "pz-fault-fn=0x%llX",
                  static_cast<unsigned long long>(reinterpret_cast<ULONG_PTR>(&fault_here)));
    OutputDebugStringA(line);
    fault_here();
}

LONG WINAPI report_filter(EXCEPTION_POINTERS* ep) {
    char line[96];
    std::snprintf(line, sizeof(line), "pz-uef code=0x%08lX address=0x%llX", ep->ExceptionRecord->ExceptionCode,
                  static_cast<unsigned long long>(reinterpret_cast<ULONG_PTR>(ep->ExceptionRecord->ExceptionAddress)));
    OutputDebugStringA(line);
    return EXCEPTION_CONTINUE_SEARCH;
}

LONG WINAPI report_execute_filter(EXCEPTION_POINTERS* ep) {
    (void)report_filter(ep);
    return EXCEPTION_EXECUTE_HANDLER;
}

LONG WINAPI exit_filter(EXCEPTION_POINTERS*) {
    ExitProcess(0x7701u);
}

LRESULT CALLBACK proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
        case WM_CREATE:
            if (g_armed && g_path == Path::Create) raise_now();
            return 0;
        case WM_PAINT:
            if (g_armed && (g_path == Path::UpdatePaint || g_path == Path::LoopPaint)) raise_now();
            if (g_armed && g_path == Path::SendInPaint) {
                g_armed = false;
                SendMessageW(h, WM_APP + 2, 1, 0);
            }
            ValidateRect(h, nullptr);
            PostMessageW(h, WM_CLOSE, 0, 0);
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_SIZE:
            if (g_armed && g_path == Path::SetWindowPosSize) raise_now();
            return 0;
        case WM_APP:
            if (g_armed && g_path == Path::Post) raise_now();
            return 0;
        case WM_APP + 1:
            if (g_armed && g_path == Path::SendFromPost) {
                g_armed = false;
                SendMessageW(h, WM_APP + 2, 1, 0);
            }
            return 0;
        case WM_APP + 2:
            if (wp == 1) {
                g_armed = true;
                raise_now();
            }
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(h, m, wp, lp);
}

int pump() {
    MSG msg{};
    for (;;) {
        const BOOL r = GetMessageW(&msg, nullptr, 0, 0);
        if (r <= 0) return r < 0 ? 84 : static_cast<int>(msg.wParam);
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

int pump_seh() {
    __try {
        return pump();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 62;
    }
}

// Modes "normal-fls" and "av-loop-paint-fls": the main thread owns an FLS slot whose callback
// reports that it ran. Natively it runs when the thread ends normally and never after a fatal end.
void WINAPI fls_callback(PVOID) {
    OutputDebugStringA("pz-fls callback ran");
}

bool arm_fls() {
    const DWORD slot = FlsAlloc(&fls_callback);
    return slot != FLS_OUT_OF_INDEXES && FlsSetValue(slot, reinterpret_cast<PVOID>(1)) != FALSE;
}

bool starts(const wchar_t* s, const wchar_t* prefix) {
    return std::wcsncmp(s, prefix, std::wcslen(prefix)) == 0 &&
           (s[std::wcslen(prefix)] == L'\0' || s[std::wcslen(prefix)] == L' ');
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR cmd, int) {
    const wchar_t* mode = cmd != nullptr ? cmd : L"";
    bool seh_loop = false;
    bool loop_paint = false;
    if (starts(mode, L"normal")) {
        g_path = Path::None;
    } else if (starts(mode, L"normal-fls")) {
        g_path = Path::None;
        if (!arm_fls()) return 85;
    } else if (starts(mode, L"av-loop-paint-fls")) {
        g_path = Path::LoopPaint;
        if (!arm_fls()) return 85;
    } else if (starts(mode, L"av-update-paint")) {
        g_path = Path::UpdatePaint;
    } else if (starts(mode, L"av-loop-paint")) {
        g_path = Path::LoopPaint;
    } else if (starts(mode, L"av-loop-paint-uef")) {
        g_path = Path::LoopPaint;
        SetUnhandledExceptionFilter(report_filter);
    } else if (starts(mode, L"av-loop-paint-uef-exit")) {
        g_path = Path::LoopPaint;
        SetUnhandledExceptionFilter(exit_filter);
    } else if (starts(mode, L"cxx-loop-paint")) {
        g_path = Path::LoopPaint;
        g_cxx = true;
    } else if (starts(mode, L"cxx-loop-paint-uef-exec")) {
        g_path = Path::LoopPaint;
        g_cxx = true;
        SetUnhandledExceptionFilter(report_execute_filter);
    } else if (starts(mode, L"av-setwindowpos-size")) {
        g_path = Path::SetWindowPosSize;
    } else if (starts(mode, L"av-send-in-paint")) {
        g_path = Path::SendInPaint;
    } else if (starts(mode, L"av-create")) {
        g_path = Path::Create;
    } else if (starts(mode, L"av-post")) {
        g_path = Path::Post;
    } else if (starts(mode, L"av-post-caught")) {
        g_path = Path::Post;
        seh_loop = true;
    } else if (starts(mode, L"av-send-caught")) {
        g_path = Path::SendFromPost;
        seh_loop = true;
    } else if (starts(mode, L"cxx-post-caught")) {
        g_path = Path::Post;
        g_cxx = true;
    } else if (starts(mode, L"cxx-send-caught")) {
        g_path = Path::SendFromPost;
        g_cxx = true;
    } else {
        return 80;
    }
    loop_paint = g_path == Path::LoopPaint || g_path == Path::SendInPaint;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = proc;
    wc.hInstance = instance;
    wc.lpszClassName = L"PzM11DesktopFaultApp";
    if (RegisterClassExW(&wc) == 0) return 81;
    g_armed = g_path == Path::Create;
    // Off-screen tool window: natively it never appears on the desktop; headless mode never shows it.
    HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName, L"pz m11 fault app", WS_POPUP,
                                -20000, -20000, 64, 64, nullptr, nullptr, instance, nullptr);
    if (hwnd == nullptr) return 82;
    g_armed = false;

    try {
        switch (g_path) {
            case Path::UpdatePaint:
                ShowWindow(hwnd, SW_SHOWNOACTIVATE);
                InvalidateRect(hwnd, nullptr, FALSE);
                g_armed = true;
                UpdateWindow(hwnd);
                break;
            case Path::LoopPaint:
            case Path::SendInPaint:
                ShowWindow(hwnd, SW_SHOWNOACTIVATE);
                InvalidateRect(hwnd, nullptr, FALSE);
                g_armed = true;
                break;
            case Path::SetWindowPosSize:
                g_armed = true;
                SetWindowPos(hwnd, nullptr, 0, 0, 80, 90, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
                break;
            case Path::Post:
                g_armed = true;
                PostMessageW(hwnd, WM_APP, 0, 0);
                break;
            case Path::SendFromPost:
                g_armed = true;
                PostMessageW(hwnd, WM_APP + 1, 0, 0);
                break;
            case Path::None:
                ShowWindow(hwnd, SW_SHOWNOACTIVATE);
                InvalidateRect(hwnd, nullptr, FALSE);
                UpdateWindow(hwnd);
                break;
            case Path::Create:
                break;
        }
    } catch (int) {
        return 61;  // Never reached natively on a kernel-callback path.
    }
    if (!loop_paint) {
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
    }
    int rc = 0;
    if (seh_loop) {
        rc = pump_seh();
    } else {
        try {
            rc = pump();
        } catch (int) {
            return 60;
        }
    }
    if (rc == 62) return 62;
    if (g_path != Path::None) return 50;  // The chosen path never raised.
    return rc;
}
