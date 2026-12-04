// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdint.h>

int _fltused = 1;

// Standard Win32 types (zero pz_* headers, zero windows.h needed for freestanding build)
typedef void* HANDLE;
typedef struct _SRWLOCK { void* Ptr; } SRWLOCK;
typedef struct _XINPUT_GAMEPAD {
    uint16_t wButtons;
    uint8_t bLeftTrigger;
    uint8_t bRightTrigger;
    int16_t sThumbLX;
    int16_t sThumbLY;
    int16_t sThumbRX;
    int16_t sThumbRY;
} XINPUT_GAMEPAD;
typedef struct _XINPUT_STATE {
    uint32_t dwPacketNumber;
    XINPUT_GAMEPAD Gamepad;
} XINPUT_STATE;

// Standard KERNEL32.dll imports (resolved by Win32ShimContext)
__declspec(dllimport) HANDLE __stdcall GetProcessHeap(void);
__declspec(dllimport) void* __stdcall HeapAlloc(HANDLE hHeap, uint32_t dwFlags, uintptr_t dwBytes);
__declspec(dllimport) int __stdcall HeapFree(HANDLE hHeap, uint32_t dwFlags, void* lpMem);
__declspec(dllimport) void* __stdcall VirtualAlloc(void* lpAddress, uintptr_t dwSize, uint32_t flAllocationType, uint32_t flProtect);
__declspec(dllimport) int __stdcall VirtualFree(void* lpAddress, uintptr_t dwSize, uint32_t dwFreeType);
__declspec(dllimport) void __stdcall InitializeSRWLock(SRWLOCK* SRWLock);
__declspec(dllimport) void __stdcall AcquireSRWLockExclusive(SRWLOCK* SRWLock);
__declspec(dllimport) void __stdcall ReleaseSRWLockExclusive(SRWLOCK* SRWLock);
__declspec(dllimport) HANDLE __stdcall CreateEventW(void* lpEventAttributes, int bManualReset, int bInitialState, const uint16_t* lpName);
__declspec(dllimport) int __stdcall SetEvent(HANDLE hEvent);
__declspec(dllimport) uint32_t __stdcall WaitForSingleObject(HANDLE hHandle, uint32_t dwMilliseconds);
__declspec(dllimport) int __stdcall CloseHandle(HANDLE hObject);
__declspec(dllimport) int __stdcall QueryPerformanceCounter(int64_t* lpPerformanceCount);
__declspec(dllimport) int __stdcall QueryPerformanceFrequency(int64_t* lpFrequency);
__declspec(dllimport) HANDLE __stdcall CreateFileW(
    const uint16_t* lpFileName, uint32_t dwDesiredAccess, uint32_t dwShareMode,
    void* lpSecurityAttributes, uint32_t dwCreationDisposition, uint32_t dwFlagsAndAttributes, HANDLE hTemplateFile);
__declspec(dllimport) int __stdcall ReadFile(HANDLE hFile, void* lpBuffer, uint32_t nNumberOfBytesToRead, uint32_t* lpNumberOfBytesRead, void* lpOverlapped);
__declspec(dllimport) int __stdcall WriteFile(HANDLE hFile, const void* lpBuffer, uint32_t nNumberOfBytesToWrite, uint32_t* lpNumberOfBytesWritten, void* lpOverlapped);
__declspec(dllimport) int __stdcall GetFileSizeEx(HANDLE hFile, int64_t* lpFileSize);

// Standard XInput1_4.dll import (resolved by Win32ShimContext -> InputService)
__declspec(dllimport) uint32_t __stdcall XInputGetState(uint32_t dwUserIndex, XINPUT_STATE* pState);

// Delay-loaded + Forwarded exports (external_forwarder_api.dll -> external_render_bridge.dll)
__declspec(dllimport) uint32_t ExtApiInit(uint32_t api_version);
__declspec(dllimport) uint32_t ExtApiBuildMortonTexture(uint32_t width, uint32_t height, uint8_t* out_morton_64kb, uint32_t out_cap);
__declspec(dllimport) uint32_t ExtApiEncodeImaAdpcm(const int16_t* pcm_samples, uint32_t sample_count, uint8_t* out_block, uint32_t out_cap);
__declspec(dllimport) uint64_t ExtApiFnv1a64(const uint8_t* data, uint32_t len);
__declspec(dllimport) uint64_t ExtApiUpdateBindlessScene(uint32_t frame_index, float stick_x, float stick_y, float* out_camera_xyzw);

// Stub helper so /NODEFAULTLIB /DELAYLOAD:external_forwarder_api.dll links a genuine
// IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT without host CRT LoadLibrary; ModuleLoader eagerly
// resolves all delay-IAT slots before execution!
void* __stdcall __delayLoadHelper2(void* pidd, void* ppfn_iat) {
    (void)pidd;
    (void)ppfn_iat;
    return (void*)0;
}

// Explicit PE static-TLS directory
typedef void(__stdcall* PIMAGE_TLS_CALLBACK_FN)(void* dll_handle, uint32_t reason, void* reserved);
typedef struct ExtImageTlsDirectory64 {
    uint64_t StartAddressOfRawData;
    uint64_t EndAddressOfRawData;
    uint64_t AddressOfIndex;
    uint64_t AddressOfCallBacks;
    uint32_t SizeOfZeroFill;
    uint32_t Characteristics;
} ExtImageTlsDirectory64;

#pragma section(".tls", read, write)
#pragma section(".tls$ZZZ", read, write)
#pragma section(".tls$ZZZZ", read, write)
#pragma section(".rdata$T", read)

__declspec(allocate(".tls")) uint64_t _tls_start = 0ULL;
__declspec(allocate(".tls$ZZZZ")) uint64_t _tls_end = 0ULL;
uint32_t _tls_index = 0u;
static volatile long g_tls_attach_count = 0;

static void __stdcall ext_tls_cb(void* h, uint32_t reason, void* res) {
    (void)h; (void)res;
    if (reason == 1u) _InterlockedIncrement(&g_tls_attach_count);
}

__declspec(allocate(".rdata$T"))
static const PIMAGE_TLS_CALLBACK_FN g_tls_callbacks[2] = { ext_tls_cb, (PIMAGE_TLS_CALLBACK_FN)0 };

__declspec(allocate(".rdata$T"))
const ExtImageTlsDirectory64 _tls_used = {
    (uint64_t)(uintptr_t)&_tls_start,
    (uint64_t)(uintptr_t)&_tls_end,
    (uint64_t)(uintptr_t)&_tls_index,
    (uint64_t)(uintptr_t)&g_tls_callbacks[0],
    0u, 0u
};

__declspec(thread) uint64_t g_ext_tls_counter = 0x4558543900000001ULL;

typedef struct ExtAppContext {
    uint64_t magic;
    uint32_t bridge_magic;
    uint32_t tls_attach_count;
    uint64_t heap_alloc_ptr;
    uint64_t vm_alloc_ptr;
    uint64_t qpc_freq;
    uint64_t qpc_start;
    uint64_t tick_fn_addr;
    uint64_t build_assets_fn_addr;
    uint64_t save_roundtrip_fn_addr;
    uint64_t read_dxil_fn_addr;
} ExtAppContext;

static SRWLOCK g_scene_lock = { (void*)0 };

static uint32_t read_sandbox_file(const uint16_t* path, uint8_t* out_buf, uint32_t cap) {
    HANDLE h = CreateFileW(path, 0x80000000u /*GENERIC_READ*/, 1u, (void*)0, 3u /*OPEN_EXISTING*/, 0x80u, (HANDLE)0);
    if (h == (HANDLE)(uintptr_t)-1 || h == (HANDLE)0) return 0u;
    int64_t sz = 0;
    if (!GetFileSizeEx(h, &sz) || sz <= 0 || (uint64_t)sz > cap) {
        CloseHandle(h);
        return 0u;
    }
    uint32_t got = 0u;
    (void)ReadFile(h, out_buf, (uint32_t)sz, &got, (void*)0);
    CloseHandle(h);
    return got;
}

__declspec(dllexport) uint32_t ext_read_dxil_asset(uint32_t which, uint8_t* out_buf, uint32_t cap) {
    // 0 = vs, 1 = ps, 2 = cs
    static const uint16_t kVs[] = u"assets\\shaders\\m9_external_bindless_sm66_vs.dxil";
    static const uint16_t kPs[] = u"assets\\shaders\\m9_external_bindless_sm66_ps.dxil";
    static const uint16_t kCs[] = u"assets\\shaders\\m9_external_bindless_sm66_cs.dxil";
    const uint16_t* p = (which == 0u) ? kVs : (which == 1u ? kPs : kCs);
    return read_sandbox_file(p, out_buf, cap);
}

__declspec(dllexport) uint64_t ext_build_assets(uint8_t* out_morton_64kb, uint32_t morton_cap, uint8_t* out_adpcm, uint32_t adpcm_cap) {
    const uint32_t m_sz = ExtApiBuildMortonTexture(128u, 128u, out_morton_64kb, morton_cap);
    int16_t pcm[256];
    for (uint32_t i = 0; i < 256u; ++i) {
        pcm[i] = (int16_t)((((i * 19u) & 255u) - 128) * 120);
    }
    const uint32_t a_sz = ExtApiEncodeImaAdpcm(pcm, 256u, out_adpcm, adpcm_cap);
    if (m_sz == 0u || a_sz == 0u) return 0ULL;
    return ExtApiFnv1a64(out_morton_64kb, m_sz) ^ ((uint64_t)a_sz << 32u);
}

__declspec(dllexport) uint64_t ext_save_roundtrip(uint64_t state_val, uint64_t frame_idx) {
    static const uint16_t kSavePath[] = u"saves\\ext_state.sav";
    uint64_t payload[2] = { state_val, frame_idx };
    HANDLE hw = CreateFileW(kSavePath, 0x40000000u /*GENERIC_WRITE*/, 0u, (void*)0, 2u /*CREATE_ALWAYS*/, 0x80u, (HANDLE)0);
    if (hw == (HANDLE)(uintptr_t)-1 || hw == (HANDLE)0) return 0ULL;
    uint32_t written = 0u;
    (void)WriteFile(hw, payload, (uint32_t)sizeof(payload), &written, (void*)0);
    CloseHandle(hw);
    if (written != (uint32_t)sizeof(payload)) return 0ULL;

    uint64_t readback[2] = { 0ULL, 0ULL };
    const uint32_t got = read_sandbox_file(kSavePath, (uint8_t*)readback, (uint32_t)sizeof(readback));
    if (got != (uint32_t)sizeof(readback) || readback[0] != state_val || readback[1] != frame_idx) {
        return 0ULL;
    }
    return ExtApiFnv1a64((const uint8_t*)readback, (uint32_t)sizeof(readback));
}

__declspec(dllexport) uint64_t ext_app_tick(uint32_t frame_index, float* out_camera_xyzw) {
    AcquireSRWLockExclusive(&g_scene_lock);
    XINPUT_STATE xst;
    xst.dwPacketNumber = 0u;
    xst.Gamepad.sThumbLX = 0;
    xst.Gamepad.sThumbLY = 0;
    (void)XInputGetState(0u, &xst);
    const float sx = (float)xst.Gamepad.sThumbLX / 32767.0f;
    const float sy = (float)xst.Gamepad.sThumbLY / 32767.0f;
    g_ext_tls_counter ^= ExtApiUpdateBindlessScene(frame_index, sx, sy, out_camera_xyzw);
    const uint64_t res = g_ext_tls_counter;
    ReleaseSRWLockExclusive(&g_scene_lock);
    return res;
}

uint64_t ext_app_exe_entry(uint64_t out_ctx_ptr, uint64_t unused) {
    (void)unused;
    volatile const ExtImageTlsDirectory64* keep = &_tls_used;
    (void)keep;

    InitializeSRWLock(&g_scene_lock);

    HANDLE heap = GetProcessHeap();
    void* hmem = HeapAlloc(heap, 0x08u /*HEAP_ZERO_MEMORY*/, 4096u);
    void* vmem = VirtualAlloc((void*)0, 65536u, 0x3000u /*MEM_COMMIT|MEM_RESERVE*/, 0x04u /*PAGE_READWRITE*/);

    HANDLE ev = CreateEventW((void*)0, 1, 0, (const uint16_t*)0);
    if (ev != (HANDLE)0) {
        SetEvent(ev);
        (void)WaitForSingleObject(ev, 0u);
        CloseHandle(ev);
    }

    int64_t freq = 0, qpc = 0;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&qpc);

    const uint32_t bridge_magic = ExtApiInit(1u);

    if (out_ctx_ptr != 0ULL) {
        ExtAppContext* ctx = (ExtAppContext*)(uintptr_t)out_ctx_ptr;
        ctx->magic = 0x4558543941505031ULL;  // "EXT9APP1"
        ctx->bridge_magic = bridge_magic;
        ctx->tls_attach_count = (uint32_t)g_tls_attach_count;
        ctx->heap_alloc_ptr = (uint64_t)(uintptr_t)hmem;
        ctx->vm_alloc_ptr = (uint64_t)(uintptr_t)vmem;
        ctx->qpc_freq = (uint64_t)freq;
        ctx->qpc_start = (uint64_t)qpc;
        ctx->tick_fn_addr = (uint64_t)(uintptr_t)&ext_app_tick;
        ctx->build_assets_fn_addr = (uint64_t)(uintptr_t)&ext_build_assets;
        ctx->save_roundtrip_fn_addr = (uint64_t)(uintptr_t)&ext_save_roundtrip;
        ctx->read_dxil_fn_addr = (uint64_t)(uintptr_t)&ext_read_dxil_asset;
    }

    if (hmem != (void*)0) HeapFree(heap, 0u, hmem);
    if (vmem != (void*)0) VirtualFree(vmem, 0u, 0x8000u /*MEM_RELEASE*/);
    return (bridge_magic == 0x45585439u) ? 0ULL : 1ULL;
}
