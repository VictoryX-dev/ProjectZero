// SPDX-License-Identifier: GPL-3.0-or-later
/* ADR-064 console services probe guest: a stand-in for a console title's runtime stub, written for
 * Project Zero.
 *
 * It loads the game runtime by name, looks the entry points up with GetProcAddress, initialises, asks
 * QueryApiImpl for the task-queue, system, analytics, user and game areas by their (provider, interface) identifier
 * pairs and calls their methods through the function table at the start of each object, by table offset
 * (slot layout as ReVIctory reads it: crates/victory-hle/src/modules/xasync.rs, xsystem.rs, the probe
 * idea from tests/fixtures/hle-probe; GPL-3.0-or-later). Loaded by Windows itself this program fails
 * with "module not found".
 *
 * Freestanding (no C runtime, zero Project Zero headers). The exit code tells how far it got:
 *   0x7001  every step passed
 *   0x2xx   the step that failed (see the returns below; the hundreds digit-pair names the step):
 *           0x201-0x20A runtime initialisation and the object (reference counting, QueryInterface)
 *           0x21x manual queue: submit, dispatch order and thread, ports, monitors, composite
 *           0x22x dispatch on another thread, wake-up, termination of a waiting dispatcher
 *           0x23x delayed callbacks
 *           0x24x termination: cancelled callbacks, refused submissions
 *           0x25x immediate queue
 *           0x26x thread-pool queue (callbacks on provider threads, concurrently), delayed callbacks, async blocks
 *           0x2Dx serialized queue (one at a time, in submission order), 0x2Ex the default and a set process queue
 *           0x27x-0x29x async blocks: begin, schedule, complete, results, run, cancel, waiting
 *           0x2Ax system area, 0x2Bx an area that is not implemented, 0x2Cx analytics area
 *           0x2F0-0x303 user area (objects, async add, handles, ids, gamertag, privileges, token, events, devices)
 *           0x320-0x328 game area (title id, feature checks, invites, events, launch)
 *           0x340-0x34F persistent local storage (objects, the path of the mounted drive, space, prompt for
 *                       space; 0x34A-0x34F: a file written, counted, read back and deleted through the path)
 *           0x360-0x36F package area (identifier, monitors, progress, availability, install, mount, enumeration)
 *           0x380-0x3B2 game-save area (initialise, hostile names, container / blob update, enumeration, read back,
 *           delete, quota, the state an earlier run left, a submit that cannot be made)
 *           0x3C0-0x3D9 networking area (offline connectivity hint, UDP port, registrations, security information and
 *           certificate verification refused, a slot that is not implemented)
 *           0x3E0-0x3F9 display area (HDR disabled, URI launch refused, screen timeout deferrals: two acquired, one
 *           closed, one left held for the runtime to release at exit - the test watches Windows for both)
 *           0x400-0x405 game UI area (profile card closed at once, text entry cancelled with E_ABORT and nothing written,
 *                       the message dialog, the error dialog and the player picker not implemented without a host)
 *           0x406-0x41F game UI dialogs with a host (command-line word "dialogs": the test's host answers the
 *                       message and error dialogs with the buttons it scripts; a dialog is cancelled; one is refused)
 *           0x430-0x433 game UI dialogs the host cannot draw (word "undrawable": the call ends with E_FAIL, no button)
 *           0x420-0x427 speech synthesis area (no voices, a synthesizer created and closed, no voice selectable, no
 *                       stream made, a closed-caption slot not implemented)
 *
 * Built three times from this file: console_services_app (a run with a data root, a manifest quota of
 * 1,000,000 bytes and 125 bytes in the title's storage folder - or none yet when the command line has
 * the word "fresh"), console_services_s_app (the same, Series S) and console_services_nostorage_app
 * (PZ_NO_STORAGE: a run with no usable data root, where every storage method says "not supported" and
 * game-save initialisation fails).
 *
 * The game-save steps leave the same saves whatever came before (container "pz_probe/slot_1" with the blobs
 * of the second update, container "CON" with one blob), so a run may follow another on the same data root.
 * Further command-line words: "again" - the saves of an earlier run must be there and read back exactly;
 * "locked" (with "again") - the host holds the staging folder of the next version of the probe container, a
 * submit must fail and leave the saves as they were. With a data root a run finds nothing or the final state.
 */
#include <windows.h>

/* The device form the analytics area must report: console_services_s_app is this file built with
 * PZ_SERIES_S, for a run whose console profile is Series S. */
#ifdef PZ_SERIES_S
#define PZ_EXPECTED_FORM "Xbox Series S"
#define PZ_EXPECTED_TITLE_ID 0x5A0000C3u /* that run also states this title id (as a title's manifest would) */
#else
#define PZ_EXPECTED_FORM "Xbox Series X"
#define PZ_EXPECTED_TITLE_ID 0x5A000001u /* nothing stated: the runtime's neutral id */
#endif

typedef long PZ_HRESULT;

__declspec(dllimport) PZ_HRESULT __stdcall XGameRuntimeInitialize(void);
__declspec(dllimport) void __stdcall XGameRuntimeUninitialize(void);

typedef PZ_HRESULT(__stdcall* InitializeApiImplEx2Fn)(unsigned long long version, unsigned long long build,
                                                      unsigned long long flags, const void* options);
typedef PZ_HRESULT(__stdcall* QueryApiImplFn)(const GUID* provider, const GUID* iid, void** out);
typedef void(__stdcall* UninitializeApiImplFn)(void);

#define PZ_SLOT(object, offset) ((*(void* const* const*)(object))[(offset) / 8u])

#define E_ABORT_HR ((PZ_HRESULT)0x80004004L)
#define E_NOTIMPL_HR ((PZ_HRESULT)0x80004001L)
#define E_NOINTERFACE_HR ((PZ_HRESULT)0x80004002L)
#define E_PENDING_HR ((PZ_HRESULT)0x8000000AL)
#define E_NOBUFFER_HR ((PZ_HRESULT)0x8007007AL)
#define NOT_SUPPORTED_HR ((PZ_HRESULT)0x80070032L)
#define E_FAIL_HR ((PZ_HRESULT)0x80004005L)

/* The areas' identifiers. */
static const GUID kTaskQueue = {0x073b7dcbu, 0x1fcfu, 0x4030u, {0x94u, 0xbeu, 0xe3u, 0xc9u, 0xebu, 0x62u, 0x34u, 0x28u}};
static const GUID kSystemProvider = {0xe349bd1au, 0xfc20u, 0x4e40u, {0xb9u, 0x9cu, 0x41u, 0x78u, 0xccu, 0x6bu, 0x40u, 0x9fu}};
static const GUID kSystemA = {0x6fd71f09u, 0x7513u, 0x49f0u, {0x89u, 0xbcu, 0xbfu, 0xafu, 0x5du, 0xf6u, 0xf8u, 0x52u}};
static const GUID kSystemB = {0x1861cf2eu, 0xe18bu, 0x4834u, {0xa9u, 0xf5u, 0xb4u, 0xa4u, 0xe6u, 0xefu, 0xb4u, 0xcfu}};
static const GUID kAnalytics = {0xb884675du, 0xb738u, 0x4a9cu, {0x81u, 0x5du, 0x9au, 0x9au, 0x1eu, 0x0cu, 0x6cu, 0x9bu}};
/* An area nobody implements: this program's own identifiers. */
static const GUID kNoSuchProvider = {0x70726f62u, 0x0003u, 0x4000u, {0x80u, 0x00u, 0x50u, 0x5au, 0x70u, 0x72u, 0x6fu, 0x62u}};
static const GUID kNoSuchInterface = {0x70726f62u, 0x0004u, 0x4000u, {0x80u, 0x00u, 0x50u, 0x5au, 0x70u, 0x72u, 0x6fu, 0x62u}};
static const GUID kIidUnknown = {0x00000000u, 0x0000u, 0x0000u, {0xc0u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x46u}};
static const GUID kIidOther = {0x70726f62u, 0x0005u, 0x4000u, {0x80u, 0x00u, 0x50u, 0x5au, 0x70u, 0x72u, 0x6fu, 0x62u}};

typedef struct AsyncBlock {
    void* queue;
    void* context;
    void(__stdcall* callback)(struct AsyncBlock*);
    ULONG_PTR internal[4];
} AsyncBlock;

typedef struct ProviderData {
    AsyncBlock* block;
    SIZE_T buffer_size;
    void* buffer;
    void* context;
} ProviderData;

typedef void(__stdcall* CallbackFn)(void* context, unsigned char canceled);
typedef void(__stdcall* MonitorFn)(void* context, void* queue, unsigned int port);
typedef void(__stdcall* TerminatedFn)(void* context);
typedef PZ_HRESULT(__stdcall* ProviderFn)(unsigned int op, const ProviderData* data);
typedef PZ_HRESULT(__stdcall* WorkFn)(AsyncBlock* block);

typedef PZ_HRESULT(__stdcall* QueryInterfaceFn)(void* self, const GUID* iid, void** out);
typedef unsigned long(__stdcall* RefFn)(void* self);
typedef PZ_HRESULT(__stdcall* GetStatusFn)(void* self, AsyncBlock* block, unsigned char wait);
typedef PZ_HRESULT(__stdcall* GetResultSizeFn)(void* self, AsyncBlock* block, SIZE_T* out);
typedef void(__stdcall* CancelFn)(void* self, AsyncBlock* block);
typedef PZ_HRESULT(__stdcall* RunFn)(void* self, AsyncBlock* block, WorkFn work);
typedef PZ_HRESULT(__stdcall* BeginFn)(void* self, AsyncBlock* block, void* context, const void* identity,
                                       const char* name, ProviderFn provider);
typedef PZ_HRESULT(__stdcall* ScheduleFn)(void* self, AsyncBlock* block, unsigned int delay);
typedef void(__stdcall* CompleteFn)(void* self, AsyncBlock* block, PZ_HRESULT result, SIZE_T required);
typedef PZ_HRESULT(__stdcall* GetResultFn)(void* self, AsyncBlock* block, const void* identity, SIZE_T size, void* buffer,
                                           SIZE_T* used);
typedef PZ_HRESULT(__stdcall* CreateFn)(void* self, unsigned int work, unsigned int completion, void** out);
typedef PZ_HRESULT(__stdcall* CompositeFn)(void* self, const void* work, const void* completion, void** out);
typedef PZ_HRESULT(__stdcall* GetPortFn)(void* self, void* queue, unsigned int port, void** out);
typedef PZ_HRESULT(__stdcall* DuplicateFn)(void* self, void* queue, void** out);
typedef unsigned char(__stdcall* DispatchFn)(void* self, void* queue, unsigned int port, unsigned int timeout);
typedef void(__stdcall* CloseFn)(void* self, void* queue);
typedef PZ_HRESULT(__stdcall* SubmitFn)(void* self, void* queue, unsigned int port, void* context, CallbackFn callback);
typedef PZ_HRESULT(__stdcall* SubmitDelayedFn)(void* self, void* queue, unsigned int port, unsigned int delay, void* context,
                                               CallbackFn callback);
typedef PZ_HRESULT(__stdcall* TerminateFn)(void* self, void* queue, unsigned char wait, void* context, TerminatedFn callback);
typedef PZ_HRESULT(__stdcall* RegisterMonitorFn)(void* self, void* queue, void* context, MonitorFn callback,
                                                 unsigned long long* token);
typedef void(__stdcall* UnregisterMonitorFn)(void* self, void* queue, unsigned long long token);
typedef unsigned char(__stdcall* GetProcessQueueFn)(void* self, void** out);
typedef void(__stdcall* SetProcessQueueFn)(void* self, void* queue);
typedef PZ_HRESULT(__stdcall* StringFn)(void* self, SIZE_T size, char* buffer, SIZE_T* used);
typedef PZ_HRESULT(__stdcall* UnimplementedFn)(void* self);

typedef struct Version {
    unsigned short major, minor, build, revision;
} Version;
typedef struct AnalyticsInfo {
    Version os;
    Version hosting_os;
    char family[64];
    char form[64];
} AnalyticsInfo;
typedef void*(__stdcall* AnalyticsFn)(void* self, AnalyticsInfo* out);

static QueryApiImplFn g_query;
static void* g_tq; /* the task-queue area object */

/* ---- what callbacks record -------------------------------------------------------------------------- */

#define MAX_RECORDS 64
static volatile LONG g_ran;
static ULONG_PTR g_ran_context[MAX_RECORDS];
static DWORD g_ran_thread[MAX_RECORDS];
static unsigned char g_ran_canceled[MAX_RECORDS];

static void __stdcall Record(void* context, unsigned char canceled) {
    LONG i = InterlockedIncrement(&g_ran) - 1;
    if (i < MAX_RECORDS) {
        g_ran_context[i] = (ULONG_PTR)context;
        g_ran_thread[i] = GetCurrentThreadId();
        g_ran_canceled[i] = canceled;
    }
}

/* Waits until *v reaches target; 0 if it did not within ms. */
static int WaitFor(volatile LONG* v, LONG target, DWORD ms) {
    ULONGLONG t0 = GetTickCount64();
    while (*v < target) {
        if (GetTickCount64() - t0 > ms) {
            return 0;
        }
        Sleep(1u);
    }
    return 1;
}

/* Two of these only finish if they run at the same time. */
static volatile LONG g_barrier, g_barrier_ok;
static void __stdcall BarrierRecord(void* context, unsigned char canceled) {
    InterlockedIncrement(&g_barrier);
    if (WaitFor(&g_barrier, 2, 5000u)) {
        InterlockedIncrement(&g_barrier_ok);
    }
    Record(context, canceled);
}

/* On a serialized queue no two of these overlap, and they run in submission order. */
static volatile LONG g_inflight, g_max_inflight, g_ser_count;
static ULONG_PTR g_ser_order[16];
static DWORD g_ser_thread[16];
static void __stdcall SerialRecord(void* context, unsigned char canceled) {
    LONG now = InterlockedIncrement(&g_inflight);
    LONG max;
    LONG i;
    (void)canceled;
    do {
        max = g_max_inflight;
    } while (now > max && InterlockedCompareExchange(&g_max_inflight, now, max) != max);
    Sleep(4u);
    /* The entry is written before the count is raised: the waiting thread reads the entries as soon as
       it sees the count. Callbacks that overlap (a queue that is not serialized) are caught by
       g_max_inflight, not by this index. */
    i = g_ser_count;
    if (i < 16) {
        g_ser_order[i] = (ULONG_PTR)context;
        g_ser_thread[i] = GetCurrentThreadId();
    }
    InterlockedIncrement(&g_ser_count);
    InterlockedDecrement(&g_inflight);
}

static volatile LONG g_terminated;
static void* g_terminated_context;
static void __stdcall Terminated(void* context) {
    g_terminated_context = context;
    InterlockedIncrement(&g_terminated);
}

static volatile LONG g_monitor_calls;
static void* g_monitor_context;
static void* g_monitor_queue;
static unsigned int g_monitor_port;
static void __stdcall Monitor(void* context, void* queue, unsigned int port) {
    g_monitor_context = context;
    g_monitor_queue = queue;
    g_monitor_port = port;
    InterlockedIncrement(&g_monitor_calls);
}

/* A thread that dispatches one callback of a queue's port and records what happened. */
typedef struct Worker {
    void* queue;
    unsigned int port;
    unsigned int timeout;
    volatile LONG started;
    unsigned char result;
    DWORD thread_id;
} Worker;

static DWORD __stdcall WorkerMain(void* p) {
    Worker* w = (Worker*)p;
    w->thread_id = GetCurrentThreadId();
    InterlockedExchange(&w->started, 1);
    w->result = ((DispatchFn)PZ_SLOT(g_tq, 0x80))(g_tq, w->queue, w->port, w->timeout);
    return 0;
}

static HANDLE StartWorker(Worker* w, void* queue, unsigned int port, unsigned int timeout) {
    HANDLE h;
    w->queue = queue;
    w->port = port;
    w->timeout = timeout;
    w->started = 0;
    w->result = 0xFF;
    w->thread_id = 0;
    h = CreateThread(NULL, 0u, &WorkerMain, w, 0u, NULL);
    if (h != NULL) {
        while (w->started == 0) {
            Sleep(1u);
        }
        Sleep(50u); /* the dispatcher is in its wait */
    }
    return h;
}

static int StringIs(const char* a, const char* b) {
    while (*a != '\0' && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

/* ---- the async provider ------------------------------------------------------------------------------ */

static volatile LONG g_prov_begin, g_prov_work, g_prov_result, g_prov_cancel, g_prov_cleanup;
static DWORD g_work_thread;
static char g_marker_schedule, g_marker_plain, g_identity;

static PZ_HRESULT __stdcall TestProvider(unsigned int op, const ProviderData* d) {
    switch (op) {
    case 0: /* begin */
        InterlockedIncrement(&g_prov_begin);
        if (d->context == &g_marker_schedule) {
            return ((ScheduleFn)PZ_SLOT(g_tq, 0x48))(g_tq, d->block, 0u);
        }
        return 0;
    case 1: /* do work: complete with a four-byte result */
        InterlockedIncrement(&g_prov_work);
        g_work_thread = GetCurrentThreadId();
        ((CompleteFn)PZ_SLOT(g_tq, 0x50))(g_tq, d->block, 0, 4u);
        return 0;
    case 2: /* get result */
        InterlockedIncrement(&g_prov_result);
        *(int*)d->buffer = 42;
        return 0;
    case 3: /* cancel */
        InterlockedIncrement(&g_prov_cancel);
        return 0;
    case 4: /* cleanup */
        InterlockedIncrement(&g_prov_cleanup);
        return 0;
    default:
        return 0;
    }
}

static volatile LONG g_done;
static DWORD g_done_thread;
static AsyncBlock* g_done_block;
static void __stdcall BlockDone(AsyncBlock* block) {
    g_done_block = block;
    g_done_thread = GetCurrentThreadId();
    InterlockedIncrement(&g_done);
}

static volatile LONG g_run_calls;
static DWORD g_run_thread;
static PZ_HRESULT __stdcall RunWork(AsyncBlock* block) {
    (void)block;
    g_run_thread = GetCurrentThreadId();
    InterlockedIncrement(&g_run_calls);
    return 0;
}

/* ---- steps ------------------------------------------------------------------------------------------- */

static AsyncBlock g_block1, g_block2, g_block3, g_block4, g_block5, g_block6, g_block7, g_block8;
static AnalyticsInfo g_info;
static char g_text[64];

static DWORD StepObjectAndManual(void) {
    void* again = NULL;
    void* qi = NULL;
    void* queue = NULL;
    void* dup = NULL;
    void* port0 = NULL;
    void* port1 = NULL;
    void* composite = NULL;
    unsigned long long token = 0;
    PZ_HRESULT hr;
    DWORD self = GetCurrentThreadId();
    HANDLE thread;
    Worker worker;
    ULONGLONG t0;

    /* The object: a second query gives the same object; AddRef / Release count (one reference per query). */
    if (g_query(&kTaskQueue, &kTaskQueue, &again) != 0 || again != g_tq) {
        return 0x20Au;
    }
    if (((RefFn)PZ_SLOT(g_tq, 0x08))(g_tq) != 3ul || ((RefFn)PZ_SLOT(g_tq, 0x10))(g_tq) != 2ul) {
        return 0x20Bu;
    }
    if (((QueryInterfaceFn)PZ_SLOT(g_tq, 0x00))(g_tq, &kIidUnknown, &qi) != 0 || qi != g_tq ||
        ((RefFn)PZ_SLOT(g_tq, 0x10))(g_tq) != 2ul) {
        return 0x20Cu;
    }
    qi = (void*)(ULONG_PTR)0x1234u;
    if (((QueryInterfaceFn)PZ_SLOT(g_tq, 0x00))(g_tq, &kIidOther, &qi) != E_NOINTERFACE_HR || qi != NULL) {
        return 0x20Du;
    }

    /* A manual queue: callbacks wait for dispatch, then run on the dispatching thread, in order. */
    if (((CreateFn)PZ_SLOT(g_tq, 0x60))(g_tq, 0u, 0u, &queue) != 0 || queue == NULL) {
        return 0x210u;
    }
    if (((RegisterMonitorFn)PZ_SLOT(g_tq, 0xb8))(g_tq, queue, (void*)(ULONG_PTR)77u, &Monitor, &token) != 0 || token == 0ull) {
        return 0x211u;
    }
    if (((SubmitFn)PZ_SLOT(g_tq, 0x90))(g_tq, queue, 0u, (void*)(ULONG_PTR)1u, &Record) != 0 ||
        ((SubmitFn)PZ_SLOT(g_tq, 0x90))(g_tq, queue, 0u, (void*)(ULONG_PTR)2u, &Record) != 0 ||
        ((SubmitFn)PZ_SLOT(g_tq, 0x90))(g_tq, queue, 0u, (void*)(ULONG_PTR)3u, &Record) != 0) {
        return 0x212u;
    }
    if (g_ran != 0) {
        return 0x213u; /* nothing runs before dispatch */
    }
    if (g_monitor_calls != 3 || g_monitor_context != (void*)(ULONG_PTR)77u || g_monitor_queue != queue || g_monitor_port != 0u) {
        return 0x214u;
    }
    if (((DispatchFn)PZ_SLOT(g_tq, 0x80))(g_tq, queue, 0u, 0u) == 0 || ((DispatchFn)PZ_SLOT(g_tq, 0x80))(g_tq, queue, 0u, 0u) == 0 ||
        ((DispatchFn)PZ_SLOT(g_tq, 0x80))(g_tq, queue, 0u, 0u) == 0) {
        return 0x215u;
    }
    if (((DispatchFn)PZ_SLOT(g_tq, 0x80))(g_tq, queue, 0u, 0u) != 0) {
        return 0x216u; /* nothing left */
    }
    if (g_ran != 3 || g_ran_context[0] != 1u || g_ran_context[1] != 2u || g_ran_context[2] != 3u || g_ran_thread[0] != self ||
        g_ran_thread[1] != self || g_ran_thread[2] != self || g_ran_canceled[0] != 0 || g_ran_canceled[1] != 0 ||
        g_ran_canceled[2] != 0) {
        return 0x217u;
    }
    ((UnregisterMonitorFn)PZ_SLOT(g_tq, 0xc0))(g_tq, queue, token);
    /* The ports are separate: a completion-port callback is not run by dispatching the work port. */
    if (((SubmitFn)PZ_SLOT(g_tq, 0x90))(g_tq, queue, 1u, (void*)(ULONG_PTR)9u, &Record) != 0 || g_monitor_calls != 3) {
        return 0x218u;
    }
    if (((DispatchFn)PZ_SLOT(g_tq, 0x80))(g_tq, queue, 0u, 0u) != 0 || ((DispatchFn)PZ_SLOT(g_tq, 0x80))(g_tq, queue, 1u, 0u) == 0 ||
        g_ran != 4 || g_ran_context[3] != 9u) {
        return 0x219u;
    }
    /* Duplicate handles are the same queue and need closing each; a composite shares the ports. */
    if (((DuplicateFn)PZ_SLOT(g_tq, 0x78))(g_tq, queue, &dup) != 0 || dup != queue) {
        return 0x21Au;
    }
    if (((GetPortFn)PZ_SLOT(g_tq, 0x70))(g_tq, queue, 0u, &port0) != 0 || ((GetPortFn)PZ_SLOT(g_tq, 0x70))(g_tq, queue, 1u, &port1) != 0 ||
        port0 == NULL || port1 == NULL || port0 == port1 ||
        ((CompositeFn)PZ_SLOT(g_tq, 0x68))(g_tq, port0, port1, &composite) != 0 || composite == NULL || composite == queue) {
        return 0x21Bu;
    }
    ((CloseFn)PZ_SLOT(g_tq, 0x88))(g_tq, dup);
    if (((SubmitFn)PZ_SLOT(g_tq, 0x90))(g_tq, composite, 0u, (void*)(ULONG_PTR)5u, &Record) != 0 ||
        ((DispatchFn)PZ_SLOT(g_tq, 0x80))(g_tq, queue, 0u, 0u) == 0 || g_ran != 5 || g_ran_context[4] != 5u) {
        return 0x21Cu;
    }
    if (((CompositeFn)PZ_SLOT(g_tq, 0x68))(g_tq, (void*)(ULONG_PTR)0x10u, port1, &dup) != (PZ_HRESULT)0x80070057L) {
        return 0x21Du; /* not a port of this runtime: invalid argument */
    }
    ((CloseFn)PZ_SLOT(g_tq, 0x88))(g_tq, composite);

    /* Another thread dispatches: it waits (no spinning is observable, the wait ends with the callback) and the
     * callback runs on that thread. */
    thread = StartWorker(&worker, queue, 0u, 10000u);
    if (thread == NULL) {
        return 0x220u;
    }
    if (((SubmitFn)PZ_SLOT(g_tq, 0x90))(g_tq, queue, 0u, (void*)(ULONG_PTR)10u, &Record) != 0) {
        return 0x221u;
    }
    if (WaitForSingleObject(thread, 10000u) != WAIT_OBJECT_0) {
        return 0x222u;
    }
    CloseHandle(thread);
    if (worker.result != 1u || g_ran != 6 || g_ran_context[5] != 10u || g_ran_thread[5] != worker.thread_id ||
        g_ran_thread[5] == self) {
        return 0x223u;
    }

    /* A delayed callback is not due yet; a waiting dispatch gets it when it comes due. */
    t0 = GetTickCount64();
    hr = ((SubmitDelayedFn)PZ_SLOT(g_tq, 0x98))(g_tq, queue, 0u, 150u, (void*)(ULONG_PTR)20u, &Record);
    if (hr != 0 || ((DispatchFn)PZ_SLOT(g_tq, 0x80))(g_tq, queue, 0u, 0u) != 0 || g_ran != 6) {
        return 0x230u;
    }
    if (((DispatchFn)PZ_SLOT(g_tq, 0x80))(g_tq, queue, 0u, 10000u) == 0 || g_ran != 7 || g_ran_context[6] != 20u ||
        GetTickCount64() - t0 < 100u) {
        return 0x231u;
    }
    /* A dispatch that times out says so. */
    t0 = GetTickCount64();
    if (((DispatchFn)PZ_SLOT(g_tq, 0x80))(g_tq, queue, 0u, 100u) != 0 || GetTickCount64() - t0 < 80u) {
        return 0x232u;
    }

    /* Termination ends a dispatcher that waits, cancels what is queued and refuses new work. */
    thread = StartWorker(&worker, queue, 1u, 10000u);
    if (thread == NULL) {
        return 0x240u;
    }
    if (((SubmitFn)PZ_SLOT(g_tq, 0x90))(g_tq, queue, 0u, (void*)(ULONG_PTR)30u, &Record) != 0 ||
        ((SubmitDelayedFn)PZ_SLOT(g_tq, 0x98))(g_tq, queue, 0u, 60000u, (void*)(ULONG_PTR)31u, &Record) != 0) {
        return 0x241u;
    }
    if (((TerminateFn)PZ_SLOT(g_tq, 0xb0))(g_tq, queue, 1u, (void*)(ULONG_PTR)99u, &Terminated) != 0) {
        return 0x242u;
    }
    if (WaitForSingleObject(thread, 10000u) != WAIT_OBJECT_0) {
        return 0x243u;
    }
    CloseHandle(thread);
    if (worker.result != 0u || g_terminated != 1 || g_terminated_context != (void*)(ULONG_PTR)99u) {
        return 0x244u;
    }
    if (g_ran != 9 || g_ran_context[7] != 30u || g_ran_canceled[7] != 1 || g_ran_context[8] != 31u || g_ran_canceled[8] != 1 ||
        g_ran_thread[7] != self) {
        return 0x245u;
    }
    if (((SubmitFn)PZ_SLOT(g_tq, 0x90))(g_tq, queue, 0u, (void*)(ULONG_PTR)32u, &Record) != E_ABORT_HR || g_ran != 9 ||
        ((DispatchFn)PZ_SLOT(g_tq, 0x80))(g_tq, queue, 0u, 0u) != 0) {
        return 0x246u;
    }
    ((CloseFn)PZ_SLOT(g_tq, 0x88))(g_tq, queue);
    return 0u;
}

static DWORD StepImmediateAndModes(void) {
    void* queue = NULL;
    DWORD self = GetCurrentThreadId();
    LONG before = g_ran;

    /* Immediate ports run the callback on the submitting thread, before the submit returns. */
    if (((CreateFn)PZ_SLOT(g_tq, 0x60))(g_tq, 3u, 3u, &queue) != 0 || queue == NULL) {
        return 0x250u;
    }
    if (((SubmitFn)PZ_SLOT(g_tq, 0x90))(g_tq, queue, 0u, (void*)(ULONG_PTR)40u, &Record) != 0 || g_ran != before + 1 ||
        g_ran_context[before] != 40u || g_ran_thread[before] != self || g_ran_canceled[before] != 0) {
        return 0x251u;
    }
    if (((DispatchFn)PZ_SLOT(g_tq, 0x80))(g_tq, queue, 0u, 0u) != 0) {
        return 0x252u; /* only manual ports are dispatched */
    }
    ((CloseFn)PZ_SLOT(g_tq, 0x88))(g_tq, queue);

    if (((CreateFn)PZ_SLOT(g_tq, 0x60))(g_tq, 7u, 0u, &queue) != (PZ_HRESULT)0x80070057L) {
        return 0x263u; /* no such mode */
    }
    return 0u;
}

static DWORD StepAsync(void) {
    void* queue = NULL;
    PZ_HRESULT hr;
    SIZE_T size = 0;
    SIZE_T used = 0;
    int result = 0;
    DWORD self = GetCurrentThreadId();
    HANDLE thread;
    Worker worker;

    if (((CreateFn)PZ_SLOT(g_tq, 0x60))(g_tq, 0u, 0u, &queue) != 0 || queue == NULL) {
        return 0x270u;
    }

    /* A call with a provider: begin (which schedules), work on the work port, completion routine on the
     * completion port, the result, cleanup. */
    g_block1.queue = queue;
    g_block1.callback = &BlockDone;
    if (((BeginFn)PZ_SLOT(g_tq, 0x38))(g_tq, &g_block1, &g_marker_schedule, &g_identity, "probe", &TestProvider) != 0 ||
        g_prov_begin != 1) {
        return 0x271u;
    }
    if (((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_block1, 0u) != E_PENDING_HR || g_prov_work != 0) {
        return 0x272u;
    }
    if (((DispatchFn)PZ_SLOT(g_tq, 0x80))(g_tq, queue, 0u, 0u) == 0 || g_prov_work != 1 || g_work_thread != self) {
        return 0x273u;
    }
    if (((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_block1, 1u) != 0 ||
        ((GetResultSizeFn)PZ_SLOT(g_tq, 0x20))(g_tq, &g_block1, &size) != 0 || size != 4u) {
        return 0x274u;
    }
    if (g_done != 0) {
        return 0x275u; /* the completion routine waits for dispatch of the completion port */
    }
    if (((DispatchFn)PZ_SLOT(g_tq, 0x80))(g_tq, queue, 1u, 0u) == 0 || g_done != 1 || g_done_block != &g_block1 ||
        g_done_thread != self) {
        return 0x276u;
    }
    if (((GetResultFn)PZ_SLOT(g_tq, 0x58))(g_tq, &g_block1, &g_marker_plain, 4u, &result, &used) != (PZ_HRESULT)0x80070057L) {
        return 0x277u; /* another call's identity */
    }
    if (((GetResultFn)PZ_SLOT(g_tq, 0x58))(g_tq, &g_block1, &g_identity, 2u, &result, &used) != E_NOBUFFER_HR) {
        return 0x278u;
    }
    hr = ((GetResultFn)PZ_SLOT(g_tq, 0x58))(g_tq, &g_block1, &g_identity, 4u, &result, &used);
    if (hr != 0 || result != 42 || used != 4u || g_prov_result != 1 || g_prov_cleanup != 1) {
        return 0x279u;
    }

    /* XAsyncRun: the title's function runs on the work port; no completion routine, no result. */
    g_block2.queue = queue;
    if (((RunFn)PZ_SLOT(g_tq, 0x30))(g_tq, &g_block2, &RunWork) != 0 || g_run_calls != 0) {
        return 0x280u;
    }
    if (((DispatchFn)PZ_SLOT(g_tq, 0x80))(g_tq, queue, 0u, 0u) == 0 || g_run_calls != 1 || g_run_thread != self ||
        ((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_block2, 0u) != 0 ||
        ((GetResultSizeFn)PZ_SLOT(g_tq, 0x20))(g_tq, &g_block2, &size) != 0 || size != 0u) {
        return 0x281u;
    }

    /* Cancel: the provider hears of it, the call fails with E_ABORT and is cleaned up. */
    g_block3.queue = queue;
    if (((BeginFn)PZ_SLOT(g_tq, 0x38))(g_tq, &g_block3, &g_marker_plain, &g_identity, "probe", &TestProvider) != 0 ||
        ((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_block3, 0u) != E_PENDING_HR) {
        return 0x290u;
    }
    ((CancelFn)PZ_SLOT(g_tq, 0x28))(g_tq, &g_block3);
    if (((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_block3, 0u) != E_ABORT_HR || g_prov_cancel != 1 || g_prov_cleanup != 2) {
        return 0x291u;
    }

    /* A wait for the status ends when another thread's dispatch has run the work. */
    thread = StartWorker(&worker, queue, 0u, 10000u);
    if (thread == NULL) {
        return 0x292u;
    }
    g_block4.queue = queue;
    if (((BeginFn)PZ_SLOT(g_tq, 0x38))(g_tq, &g_block4, &g_marker_schedule, &g_identity, "probe", &TestProvider) != 0) {
        return 0x293u;
    }
    if (((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_block4, 1u) != 0 || g_prov_work != 2 || g_work_thread != worker.thread_id ||
        g_work_thread == self) {
        return 0x294u;
    }
    if (WaitForSingleObject(thread, 10000u) != WAIT_OBJECT_0) {
        return 0x295u;
    }
    CloseHandle(thread);
    if (((GetResultFn)PZ_SLOT(g_tq, 0x58))(g_tq, &g_block4, &g_identity, 4u, &result, &used) != 0 || g_prov_cleanup != 3) {
        return 0x296u;
    }
    ((CloseFn)PZ_SLOT(g_tq, 0x88))(g_tq, queue);
    return 0u;
}

static DWORD StepThreadPool(void) {
    void* queue = NULL;
    DWORD self = GetCurrentThreadId();
    LONG before;
    LONG d;
    LONG r;
    SIZE_T size = 0;
    SIZE_T used = 0;
    int result = 0;
    ULONGLONG t0;
    unsigned long long token = 0;

    /* A thread-pool queue: callbacks run on other threads, two of them at the same time. */
    if (((CreateFn)PZ_SLOT(g_tq, 0x60))(g_tq, 1u, 1u, &queue) != 0 || queue == NULL) {
        return 0x260u;
    }
    if (((RegisterMonitorFn)PZ_SLOT(g_tq, 0xb8))(g_tq, queue, (void*)(ULONG_PTR)78u, &Monitor, &token) != 0 || token == 0ull) {
        return 0x261u;
    }
    before = g_ran;
    g_barrier = 0;
    g_barrier_ok = 0;
    if (((SubmitFn)PZ_SLOT(g_tq, 0x90))(g_tq, queue, 0u, (void*)(ULONG_PTR)50u, &BarrierRecord) != 0 ||
        ((SubmitFn)PZ_SLOT(g_tq, 0x90))(g_tq, queue, 0u, (void*)(ULONG_PTR)51u, &BarrierRecord) != 0) {
        return 0x262u;
    }
    if (!WaitFor(&g_ran, before + 2, 10000u) || g_barrier_ok != 2) {
        return 0x263u;
    }
    if (g_ran_thread[before] == self || g_ran_thread[before + 1] == self || g_ran_thread[before] == g_ran_thread[before + 1]) {
        return 0x264u;
    }
    if (g_monitor_calls != 5 || g_monitor_context != (void*)(ULONG_PTR)78u || g_monitor_queue != queue || g_monitor_port != 0u) {
        return 0x265u;
    }
    /* The completion port is a pool as well; only manual ports are dispatched. */
    if (((SubmitFn)PZ_SLOT(g_tq, 0x90))(g_tq, queue, 1u, (void*)(ULONG_PTR)52u, &Record) != 0 ||
        !WaitFor(&g_ran, before + 3, 10000u) || g_ran_context[before + 2] != 52u || g_ran_thread[before + 2] == self ||
        g_ran_canceled[before + 2] != 0 || g_monitor_port != 1u) {
        return 0x266u;
    }
    if (((DispatchFn)PZ_SLOT(g_tq, 0x80))(g_tq, queue, 0u, 0u) != 0) {
        return 0x267u;
    }
    /* A delayed callback waits out its delay and then runs on a pool thread. */
    t0 = GetTickCount64();
    if (((SubmitDelayedFn)PZ_SLOT(g_tq, 0x98))(g_tq, queue, 0u, 150u, (void*)(ULONG_PTR)53u, &Record) != 0) {
        return 0x268u;
    }
    Sleep(50u);
    if (g_ran != before + 3) {
        return 0x268u;
    }
    if (!WaitFor(&g_ran, before + 4, 10000u) || g_ran_context[before + 3] != 53u || g_ran_thread[before + 3] == self ||
        GetTickCount64() - t0 < 100u) {
        return 0x269u;
    }
    ((UnregisterMonitorFn)PZ_SLOT(g_tq, 0xc0))(g_tq, queue, token);

    /* An async call on the pool queue: the provider's work and the completion routine run on pool threads. */
    d = g_done;
    g_block5.queue = queue;
    g_block5.callback = &BlockDone;
    if (((BeginFn)PZ_SLOT(g_tq, 0x38))(g_tq, &g_block5, &g_marker_schedule, &g_identity, "probe", &TestProvider) != 0) {
        return 0x26Au;
    }
    if (((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_block5, 1u) != 0) {
        return 0x26Bu;
    }
    if (!WaitFor(&g_done, d + 1, 10000u) || g_done_block != &g_block5 || g_done_thread == self) {
        return 0x26Cu;
    }
    if (g_work_thread == self || g_work_thread == 0u) {
        return 0x26Du;
    }
    if (((GetResultSizeFn)PZ_SLOT(g_tq, 0x20))(g_tq, &g_block5, &size) != 0 || size != 4u ||
        ((GetResultFn)PZ_SLOT(g_tq, 0x58))(g_tq, &g_block5, &g_identity, 4u, &result, &used) != 0 || result != 42) {
        return 0x26Eu;
    }
    /* XAsyncRun on the pool: the title's function runs on a pool thread. */
    r = g_run_calls;
    g_block6.queue = queue;
    if (((RunFn)PZ_SLOT(g_tq, 0x30))(g_tq, &g_block6, &RunWork) != 0 ||
        ((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_block6, 1u) != 0 || g_run_calls != r + 1 || g_run_thread == self) {
        return 0x26Fu;
    }

    /* Termination cancels what waits out a delay (on the terminating thread) and refuses new work. */
    before = g_ran;
    g_terminated = 0;
    if (((SubmitDelayedFn)PZ_SLOT(g_tq, 0x98))(g_tq, queue, 0u, 60000u, (void*)(ULONG_PTR)54u, &Record) != 0) {
        return 0x270u;
    }
    if (((TerminateFn)PZ_SLOT(g_tq, 0xb0))(g_tq, queue, 1u, (void*)(ULONG_PTR)97u, &Terminated) != 0 || g_terminated != 1 ||
        g_terminated_context != (void*)(ULONG_PTR)97u) {
        return 0x271u;
    }
    if (g_ran != before + 1 || g_ran_context[before] != 54u || g_ran_canceled[before] != 1 || g_ran_thread[before] != self) {
        return 0x272u;
    }
    if (((SubmitFn)PZ_SLOT(g_tq, 0x90))(g_tq, queue, 0u, (void*)(ULONG_PTR)55u, &Record) != E_ABORT_HR) {
        return 0x273u;
    }
    ((CloseFn)PZ_SLOT(g_tq, 0x88))(g_tq, queue);
    return 0u;
}

static DWORD StepSerialized(void) {
    void* queue = NULL;
    DWORD self = GetCurrentThreadId();
    LONG before;
    LONG d;
    LONG i;

    /* A serialized queue: on another thread, one callback at a time, in submission order. */
    if (((CreateFn)PZ_SLOT(g_tq, 0x60))(g_tq, 2u, 2u, &queue) != 0 || queue == NULL) {
        return 0x2D0u;
    }
    for (i = 0; i < 8; ++i) {
        if (((SubmitFn)PZ_SLOT(g_tq, 0x90))(g_tq, queue, 0u, (void*)(ULONG_PTR)(100u + (unsigned)i), &SerialRecord) != 0) {
            return 0x2D1u;
        }
    }
    if (!WaitFor(&g_ser_count, 8, 10000u)) {
        return 0x2D2u;
    }
    for (i = 0; i < 8; ++i) {
        if (g_ser_order[i] != (ULONG_PTR)(100u + (unsigned)i) || g_ser_thread[i] == self) {
            return 0x2D3u;
        }
    }
    if (g_max_inflight != 1) {
        return 0x2D4u;
    }
    /* The completion port of an async call on it is serialized as well. */
    d = g_done;
    g_block7.queue = queue;
    g_block7.callback = &BlockDone;
    if (((BeginFn)PZ_SLOT(g_tq, 0x38))(g_tq, &g_block7, &g_marker_schedule, &g_identity, "probe", &TestProvider) != 0 ||
        ((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_block7, 1u) != 0 || !WaitFor(&g_done, d + 1, 10000u) ||
        g_done_block != &g_block7 || g_done_thread == self || g_work_thread == self) {
        return 0x2D5u;
    }
    /* A delayed callback does not hold up the ones submitted after it. */
    if (((SubmitDelayedFn)PZ_SLOT(g_tq, 0x98))(g_tq, queue, 0u, 100u, (void*)(ULONG_PTR)200u, &SerialRecord) != 0 ||
        ((SubmitFn)PZ_SLOT(g_tq, 0x90))(g_tq, queue, 0u, (void*)(ULONG_PTR)201u, &SerialRecord) != 0 ||
        !WaitFor(&g_ser_count, 10, 10000u) || g_ser_order[8] != 201u || g_ser_order[9] != 200u || g_max_inflight != 1) {
        return 0x2D6u;
    }
    /* Termination cancels a delayed callback on the terminating thread. */
    before = g_ran;
    if (((SubmitDelayedFn)PZ_SLOT(g_tq, 0x98))(g_tq, queue, 1u, 60000u, (void*)(ULONG_PTR)202u, &Record) != 0 ||
        ((TerminateFn)PZ_SLOT(g_tq, 0xb0))(g_tq, queue, 1u, NULL, NULL) != 0 || g_ran != before + 1 ||
        g_ran_context[before] != 202u || g_ran_canceled[before] != 1 || g_ran_thread[before] != self) {
        return 0x2D7u;
    }
    ((CloseFn)PZ_SLOT(g_tq, 0x88))(g_tq, queue);
    return 0u;
}

static DWORD StepProcessQueue(void) {
    void* pq = NULL;
    void* port = NULL;
    void* mq = NULL;
    DWORD self = GetCurrentThreadId();
    LONG before;
    LONG d;
    LONG r;

    /* Before the title sets a queue, the process queue is a thread-pool queue made on first use. */
    if (((GetProcessQueueFn)PZ_SLOT(g_tq, 0xc8))(g_tq, &pq) != 1 || pq == NULL) {
        return 0x2E0u;
    }
    before = g_ran;
    if (((SubmitFn)PZ_SLOT(g_tq, 0x90))(g_tq, NULL, 0u, (void*)(ULONG_PTR)300u, &Record) != 0 ||
        !WaitFor(&g_ran, before + 1, 10000u) || g_ran_context[before] != 300u || g_ran_thread[before] == self) {
        return 0x2E1u;
    }
    if (((GetPortFn)PZ_SLOT(g_tq, 0x70))(g_tq, NULL, 1u, &port) != 0 || port == NULL) {
        return 0x2E2u;
    }
    d = g_done;
    r = g_run_calls;
    g_block8.queue = NULL;
    g_block8.callback = &BlockDone;
    if (((RunFn)PZ_SLOT(g_tq, 0x30))(g_tq, &g_block8, &RunWork) != 0 || ((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_block8, 1u) != 0 ||
        g_run_calls != r + 1 || g_run_thread == self || !WaitFor(&g_done, d + 1, 10000u) || g_done_block != &g_block8 ||
        g_done_thread == self) {
        return 0x2E3u;
    }
    ((CloseFn)PZ_SLOT(g_tq, 0x88))(g_tq, pq);

    /* A queue the title sets takes the place of the default: its port is dispatched by hand. */
    if (((CreateFn)PZ_SLOT(g_tq, 0x60))(g_tq, 0u, 0u, &mq) != 0 || mq == NULL) {
        return 0x2E4u;
    }
    ((SetProcessQueueFn)PZ_SLOT(g_tq, 0xd0))(g_tq, mq);
    before = g_ran;
    if (((SubmitFn)PZ_SLOT(g_tq, 0x90))(g_tq, NULL, 0u, (void*)(ULONG_PTR)301u, &Record) != 0 || g_ran != before ||
        ((DispatchFn)PZ_SLOT(g_tq, 0x80))(g_tq, mq, 0u, 0u) == 0 || g_ran != before + 1 || g_ran_context[before] != 301u ||
        g_ran_thread[before] != self) {
        return 0x2E5u;
    }
    /* Cleared by the title: there is none, and a callback for it is refused. */
    ((SetProcessQueueFn)PZ_SLOT(g_tq, 0xd0))(g_tq, NULL);
    if (((GetProcessQueueFn)PZ_SLOT(g_tq, 0xc8))(g_tq, &pq) != 0 || pq != NULL ||
        ((SubmitFn)PZ_SLOT(g_tq, 0x90))(g_tq, NULL, 0u, (void*)(ULONG_PTR)302u, &Record) != (PZ_HRESULT)0x80070057L) {
        return 0x2E6u;
    }
    ((CloseFn)PZ_SLOT(g_tq, 0x88))(g_tq, mq);
    return 0u;
}

static DWORD StepSystem(void) {
    void* system_a = NULL;
    void* system_b = NULL;
    void* analytics = NULL;
    void* none = (void*)(ULONG_PTR)0x1234u;
    SIZE_T used = 0;
    void* back;

    if (g_query(&kSystemProvider, &kSystemA, &system_a) != 0 || system_a == NULL ||
        g_query(&kSystemProvider, &kSystemB, &system_b) != 0 || system_b != system_a) {
        return 0x2A0u;
    }
    if (((StringFn)PZ_SLOT(system_a, 0x18))(system_a, 64u, g_text, &used) != 0 || used != 39u ||
        !StringIs(g_text, "00000000000000000000000000000000000001")) {
        return 0x2A1u;
    }
    if (((StringFn)PZ_SLOT(system_a, 0x20))(system_a, 16u, g_text, &used) != 0 || used != 7u || !StringIs(g_text, "RETAIL")) {
        return 0x2A2u;
    }
    if (((StringFn)PZ_SLOT(system_a, 0x28))(system_a, 45u, g_text, &used) != 0 || used != 45u ||
        !StringIs(g_text, "UHJvamVjdCBaZXJvIGVtdWxhdGVkIGRldmljZSBpZCE=")) {
        return 0x2A3u;
    }
    used = 0;
    if (((StringFn)PZ_SLOT(system_a, 0x28))(system_a, 44u, g_text, &used) != E_NOBUFFER_HR || used != 0u) {
        return 0x2A4u; /* one byte short */
    }
    /* A slot nobody implements fails explicitly (and is recorded). */
    if (((UnimplementedFn)PZ_SLOT(system_a, 0x30))(system_a) != E_NOTIMPL_HR) {
        return 0x2A5u;
    }

    /* An area that is not implemented fails with "not supported" and leaves the object alone. */
    if (g_query(&kNoSuchProvider, &kNoSuchInterface, &none) != NOT_SUPPORTED_HR || none != (void*)(ULONG_PTR)0x1234u) {
        return 0x2B0u;
    }

    if (g_query(&kAnalytics, &kAnalytics, &analytics) != 0 || analytics == NULL) {
        return 0x2C0u;
    }
    back = ((AnalyticsFn)PZ_SLOT(analytics, 0x18))(analytics, &g_info);
    if (back != (void*)&g_info || g_info.os.major != 10u || g_info.os.minor != 0u || g_info.os.build != 22000u ||
        g_info.hosting_os.build != 22000u || !StringIs(g_info.family, "Xbox") || !StringIs(g_info.form, PZ_EXPECTED_FORM)) {
        return 0x2C1u;
    }
    return 0u;
}

/* ---- the user and game areas ------------------------------------------------------------------------- */

/* The identifiers (ReVIctory xuser.rs, xgame.rs). */
static const GUID kUserProvider = {0x01acd177u, 0x91f9u, 0x4763u, {0xa3u, 0x8eu, 0xccu, 0xbbu, 0x55u, 0xceu, 0x32u, 0xe0u}};
static const GUID kUserIface = {0xeb9bf948u, 0x18dcu, 0x4d82u, {0xbbu, 0xccu, 0x40u, 0xe0u, 0xa8u, 0x09u, 0xc4u, 0xc0u}};
static const GUID kGamertagIface = {0xcef4fac0u, 0x7676u, 0x4a94u, {0xa1u, 0x19u, 0x4cu, 0x43u, 0xf9u, 0xebu, 0x5bu, 0x74u}};
static const GUID kDevicesProvider = {0x7d824997u, 0x10dcu, 0x45abu, {0x86u, 0xb7u, 0x27u, 0x37u, 0x76u, 0x7cu, 0x0bu, 0xf1u}};
static const GUID kDevicesIface = {0x0cc6a956u, 0xe7e1u, 0x4fdfu, {0x93u, 0x41u, 0x9du, 0x5du, 0xa6u, 0x49u, 0xebu, 0xc8u}};
static const GUID kTitleProvider = {0x973a344eu, 0x24bfu, 0x4d0fu, {0x84u, 0x57u, 0x56u, 0xc5u, 0x34u, 0x89u, 0x2bu, 0x29u}};
static const GUID kTitleIface = {0x2549f142u, 0x6419u, 0x4a06u, {0x97u, 0xb5u, 0x93u, 0x1au, 0xabu, 0x7cu, 0x2fu, 0x34u}};
static const GUID kFeatures = {0x8836fe87u, 0xedb9u, 0x4fe3u, {0x8du, 0xadu, 0x05u, 0xf0u, 0xd2u, 0xcdu, 0x5bu, 0x40u}};
static const GUID kInvites = {0x0651aae2u, 0x4012u, 0x4077u, {0xbfu, 0x84u, 0x8bu, 0x90u, 0x97u, 0x09u, 0x0eu, 0x2cu}};
static const GUID kEvents = {0xbbfbdcc7u, 0xbfe7u, 0x409bu, {0xa5u, 0xcau, 0xedu, 0xf0u, 0x54u, 0x96u, 0x0bu, 0x4du}};

#define USER_NOT_FOUND_HR ((PZ_HRESULT)0x89245104L)
#define FAILED_TOKEN_HR ((PZ_HRESULT)0x89245111L)
#define E_INVALIDARG_HR ((PZ_HRESULT)0x80070057L)

typedef PZ_HRESULT(__stdcall* UserOutFn)(void* self, const void* user, void* out);
typedef PZ_HRESULT(__stdcall* UserFindFn)(void* self, unsigned long long id, const void** out);
typedef PZ_HRESULT(__stdcall* UserAddFn)(void* self, unsigned int options, AsyncBlock* block);
typedef PZ_HRESULT(__stdcall* UserAddResultFn)(void* self, AsyncBlock* block, const void** out);
typedef PZ_HRESULT(__stdcall* UserGamertagFn)(void* self, const void* user, unsigned int component, SIZE_T size, char* buffer,
                                              SIZE_T* used);
typedef PZ_HRESULT(__stdcall* UserPrivilegeFn)(void* self, const void* user, unsigned int options, unsigned int privilege,
                                               unsigned char* has, unsigned int* reason);
typedef PZ_HRESULT(__stdcall* UserResolveFn)(void* self, const void* user, unsigned int options, unsigned int privilege,
                                             AsyncBlock* block);
typedef PZ_HRESULT(__stdcall* UserBlockFn)(void* self, AsyncBlock* block);
typedef PZ_HRESULT(__stdcall* UserTokenFn)(void* self, const void* user, unsigned int options, const char* method, const char* url,
                                           SIZE_T header_count, const void* headers, SIZE_T body_size, const void* body,
                                           AsyncBlock* block);
typedef PZ_HRESULT(__stdcall* UserTokenResultFn)(void* self, AsyncBlock* block, SIZE_T size, void* buffer, const void** data,
                                                 SIZE_T* used);
typedef PZ_HRESULT(__stdcall* RegisterEventFn)(void* self, void* queue, void* context, void* callback, unsigned long long* out);
typedef unsigned char(__stdcall* UnregisterEventFn)(void* self, unsigned long long token, unsigned char wait);
typedef int(__stdcall* UserCompareFn)(void* self, const void* a, const void* b);
typedef PZ_HRESULT(__stdcall* UserDuplicateFn)(void* self, const void* user, const void** out);
typedef void(__stdcall* UserCloseFn)(void* self, const void* user);
typedef PZ_HRESULT(__stdcall* DevicesFindFn)(void* self, const void* device, const void** out);

static AsyncBlock g_block9, g_block10, g_block11, g_block12;
static const void* g_user_handle; /* the one user's handle, kept for the game-save area */

static DWORD StepUser(void) {
    void* user = NULL;
    void* user_b = NULL;
    void* gamertag = NULL;
    void* devices = NULL;
    void* mq = NULL;
    void* back = NULL;
    const void* h = NULL;
    const void* h2 = NULL;
    const void* h3 = NULL;
    unsigned long long id = 0;
    unsigned long long tok = 0;
    unsigned long long tok2 = 0;
    unsigned int word = 9u;
    unsigned int reason = 7u;
    unsigned char flag = 1u;
    SIZE_T used = 0;
    LONG d;

    /* The main object under both of its identifiers, the gamertag object and the devices object. */
    if (g_query(&kUserProvider, &kUserIface, &user) != 0 || user == NULL || g_query(&kUserProvider, &kUserProvider, &user_b) != 0 ||
        user_b != user || g_query(&kUserProvider, &kGamertagIface, &gamertag) != 0 || gamertag == NULL || gamertag == user ||
        g_query(&kDevicesProvider, &kDevicesIface, &devices) != 0 || devices == NULL) {
        return 0x2F0u;
    }
    if (((QueryInterfaceFn)PZ_SLOT(user, 0x00))(user, &kIidUnknown, &back) != 0 || back != user ||
        ((QueryInterfaceFn)PZ_SLOT(user, 0x00))(user, &kUserIface, &back) != 0 || back != user ||
        ((QueryInterfaceFn)PZ_SLOT(user, 0x00))(user, &kIidOther, &back) != E_NOINTERFACE_HR || back != NULL) {
        return 0x2F1u;
    }

    /* Adding the user completes through the async block: on a manual completion port the routine only
     * runs when the title dispatches it. The result is the user's handle. */
    if (((CreateFn)PZ_SLOT(g_tq, 0x60))(g_tq, 0u, 0u, &mq) != 0 || mq == NULL) {
        return 0x2F2u;
    }
    d = g_done;
    g_block9.queue = mq;
    g_block9.callback = &BlockDone;
    if (((UserAddFn)PZ_SLOT(user, 0x38))(user, 1u, &g_block9) != 0 || ((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_block9, 0u) != 0 ||
        g_done != d || ((DispatchFn)PZ_SLOT(g_tq, 0x80))(g_tq, mq, 1u, 0u) == 0 || g_done != d + 1 || g_done_block != &g_block9) {
        return 0x2F3u;
    }
    if (((UserAddResultFn)PZ_SLOT(user, 0x40))(user, &g_block9, NULL) != E_INVALIDARG_HR ||
        ((UserAddResultFn)PZ_SLOT(user, 0x40))(user, &g_block9, &h) != 0 || h == NULL) {
        return 0x2F4u;
    }
    g_user_handle = h; /* the game-save area asks for it */
    /* A second add with another option set (no completion routine, the cleared process queue) is the same user. */
    if (((UserAddFn)PZ_SLOT(user, 0x38))(user, 0u, &g_block10) != 0 || ((UserAddResultFn)PZ_SLOT(user, 0x40))(user, &g_block10, &h2) != 0 ||
        h2 != h) {
        return 0x2F5u;
    }
    ((CloseFn)PZ_SLOT(g_tq, 0x88))(g_tq, mq);

    /* Handles: duplicate is the same handle, compare, close; anything else is refused. */
    if (((UserDuplicateFn)PZ_SLOT(user, 0x18))(user, h, &h3) != 0 || h3 != h || ((UserCompareFn)PZ_SLOT(user, 0x28))(user, h, h3) != 0 ||
        ((UserCompareFn)PZ_SLOT(user, 0x28))(user, h, NULL) == 0) {
        return 0x2F6u;
    }
    ((UserCloseFn)PZ_SLOT(user, 0x20))(user, h3);
    h3 = NULL;
    if (((UserDuplicateFn)PZ_SLOT(user, 0x18))(user, NULL, &h3) != E_INVALIDARG_HR ||
        ((UserDuplicateFn)PZ_SLOT(user, 0x18))(user, g_text, &h3) != E_INVALIDARG_HR || h3 != NULL ||
        ((UserOutFn)PZ_SLOT(user, 0x58))(user, g_text, &id) != E_INVALIDARG_HR) {
        return 0x2F7u;
    }

    /* Identity: the fixed ids, and the lookups by them. */
    if (((UserOutFn)PZ_SLOT(user, 0x58))(user, h, &id) != 0 || id != 0x0009000000000001ull ||
        ((UserFindFn)PZ_SLOT(user, 0x60))(user, id, &h3) != 0 || h3 != h ||
        ((UserFindFn)PZ_SLOT(user, 0x60))(user, 5ull, &h3) != USER_NOT_FOUND_HR) {
        return 0x2F8u;
    }
    id = 0;
    h3 = NULL;
    if (((UserOutFn)PZ_SLOT(user, 0x48))(user, h, &id) != 0 || id != 1ull || ((UserFindFn)PZ_SLOT(user, 0x50))(user, 1ull, &h3) != 0 ||
        h3 != h || ((UserFindFn)PZ_SLOT(user, 0x50))(user, 2ull, &h3) != USER_NOT_FOUND_HR) {
        return 0x2F9u;
    }

    /* Never a guest, signed in, an adult. */
    if (((UserOutFn)PZ_SLOT(user, 0x68))(user, h, &flag) != 0 || flag != 0u || ((UserOutFn)PZ_SLOT(user, 0x70))(user, h, &word) != 0 ||
        word != 0u || ((UserOutFn)PZ_SLOT(user, 0x98))(user, h, &word) != 0 || word != 3u) {
        return 0x2FAu;
    }

    /* The gamertag through both slots; the modern suffix is empty; one byte short is refused. */
    used = 0;
    if (((UserGamertagFn)PZ_SLOT(user, 0x78))(user, h, 0u, 64u, g_text, &used) != 0 || used != 7u || !StringIs(g_text, "Player") ||
        ((UserGamertagFn)PZ_SLOT(gamertag, 0x18))(gamertag, h, 1u, 64u, g_text, &used) != 0 || used != 7u || !StringIs(g_text, "Player") ||
        ((UserGamertagFn)PZ_SLOT(gamertag, 0x18))(gamertag, h, 3u, 7u, g_text, &used) != 0 || !StringIs(g_text, "Player")) {
        return 0x2FBu;
    }
    if (((UserGamertagFn)PZ_SLOT(gamertag, 0x18))(gamertag, h, 2u, 64u, g_text, &used) != 0 || used != 1u || g_text[0] != '\0') {
        return 0x2FCu;
    }
    used = 0;
    if (((UserGamertagFn)PZ_SLOT(gamertag, 0x18))(gamertag, h, 0u, 6u, g_text, &used) != E_NOBUFFER_HR || used != 0u ||
        ((UserGamertagFn)PZ_SLOT(gamertag, 0x18))(gamertag, NULL, 0u, 64u, g_text, &used) != E_INVALIDARG_HR) {
        return 0x2FDu;
    }

    /* Every privilege is held; resolving one completes at once. */
    flag = 0u;
    if (((UserPrivilegeFn)PZ_SLOT(user, 0xa0))(user, h, 0u, 254u, &flag, &reason) != 0 || flag != 1u || reason != 0u) {
        return 0x2FEu;
    }
    if (((UserResolveFn)PZ_SLOT(user, 0xa8))(user, h, 0u, 254u, &g_block11) != 0 ||
        ((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_block11, 0u) != 0 || ((UserBlockFn)PZ_SLOT(user, 0xb0))(user, &g_block11) != 0) {
        return 0x2FFu;
    }

    /* A token and signature cannot be had offline: the documented failure, through the block. */
    if (((UserTokenFn)PZ_SLOT(user, 0xb8))(user, h, 0u, "GET", "https://example.invalid/", 0u, NULL, 0u, NULL, &g_block12) != 0 ||
        ((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_block12, 0u) != FAILED_TOKEN_HR ||
        ((UserTokenResultFn)PZ_SLOT(user, 0xc8))(user, &g_block12, 0u, NULL, NULL, &used) != FAILED_TOKEN_HR) {
        return 0x300u;
    }

    /* Registrations for events nothing raises offline: tokens, and unregistering them. */
    if (((RegisterEventFn)PZ_SLOT(user, 0x108))(user, NULL, NULL, NULL, &tok) != 0 || tok == 0ull ||
        ((RegisterEventFn)PZ_SLOT(user, 0x108))(user, NULL, NULL, NULL, &tok2) != 0 || tok2 == tok || tok2 == 0ull ||
        ((RegisterEventFn)PZ_SLOT(user, 0x108))(user, NULL, NULL, NULL, NULL) != E_INVALIDARG_HR ||
        ((UnregisterEventFn)PZ_SLOT(user, 0x110))(user, tok, 1u) != 1u || ((UnregisterEventFn)PZ_SLOT(user, 0x110))(user, 0ull, 1u) != 0u ||
        ((UnregisterEventFn)PZ_SLOT(user, 0x110))(user, 1000000ull, 1u) != 0u) {
        return 0x301u;
    }

    /* The devices object: no input device belongs to a user; association events never come. */
    h3 = h;
    if (((DevicesFindFn)PZ_SLOT(devices, 0x18))(devices, NULL, &h3) != USER_NOT_FOUND_HR ||
        ((RegisterEventFn)PZ_SLOT(devices, 0x20))(devices, NULL, NULL, NULL, &tok) != 0 || tok == 0ull ||
        ((UnregisterEventFn)PZ_SLOT(devices, 0x28))(devices, tok, 0u) != 1u) {
        return 0x302u;
    }

    /* A slot nobody implements (maximum users) fails explicitly and is recorded. */
    if (((UnimplementedFn)PZ_SLOT(user, 0x30))(user) != E_NOTIMPL_HR) {
        return 0x303u;
    }
    return 0u;
}

typedef PZ_HRESULT(__stdcall* TitleIdFn)(void* self, unsigned int* out);
typedef unsigned char(__stdcall* FeatureFn)(void* self, unsigned int feature);
typedef PZ_HRESULT(__stdcall* EventWriteFn)(void* self, const void* user, const char* config, const char* session, const char* name,
                                            const char* dimensions, const char* measurements);

static DWORD StepGame(void) {
    void* title = NULL;
    void* features = NULL;
    void* invites = NULL;
    void* events = NULL;
    void* back = NULL;
    unsigned int title_id = 0;
    unsigned long long tok = 0;
    unsigned int f;
    static const unsigned int served[] = {2u, 3u, 4u, 5u, 6u, 7u, 8u, 10u, 11u, 12u, 13u, 15u, 16u, 18u, 20u};
    static const unsigned int absent[] = {0u, 1u, 9u, 14u, 17u, 19u, 21u, 22u, 1000u};

    if (g_query(&kTitleProvider, &kTitleIface, &title) != 0 || title == NULL || g_query(&kFeatures, &kFeatures, &features) != 0 ||
        features == NULL || g_query(&kInvites, &kInvites, &invites) != 0 || invites == NULL ||
        g_query(&kEvents, &kEvents, &events) != 0 || events == NULL || title == features || invites == events) {
        return 0x320u;
    }
    /* An identifier is asked as provider and interface together: the title's id as the interface of another area is not an area. */
    if (g_query(&kFeatures, &kInvites, &back) != NOT_SUPPORTED_HR || back != NULL) {
        return 0x321u;
    }
    if (((QueryInterfaceFn)PZ_SLOT(title, 0x00))(title, &kTitleIface, &back) != 0 || back != title ||
        ((QueryInterfaceFn)PZ_SLOT(title, 0x00))(title, &kFeatures, &back) != E_NOINTERFACE_HR) {
        return 0x322u;
    }

    /* The title id: the run's (PZ_EXPECTED_TITLE_ID). */
    if (((TitleIdFn)PZ_SLOT(title, 0x18))(title, &title_id) != 0 || title_id != PZ_EXPECTED_TITLE_ID ||
        ((TitleIdFn)PZ_SLOT(title, 0x18))(title, NULL) != E_INVALIDARG_HR) {
        return 0x323u;
    }

    /* Feature checks: exactly the runtime areas this runtime serves. */
    for (f = 0; f < sizeof(served) / sizeof(served[0]); ++f) {
        if (((FeatureFn)PZ_SLOT(features, 0x18))(features, served[f]) != 1u) {
            return 0x324u;
        }
    }
    for (f = 0; f < sizeof(absent) / sizeof(absent[0]); ++f) {
        if (((FeatureFn)PZ_SLOT(features, 0x18))(features, absent[f]) != 0u) {
            return 0x325u;
        }
    }

    /* Invites never arrive offline; the registration hands out a token. */
    if (((RegisterEventFn)PZ_SLOT(invites, 0x18))(invites, NULL, NULL, NULL, &tok) != 0 || tok == 0ull ||
        ((RegisterEventFn)PZ_SLOT(invites, 0x18))(invites, NULL, NULL, NULL, NULL) != E_INVALIDARG_HR ||
        ((UnregisterEventFn)PZ_SLOT(invites, 0x20))(invites, tok, 1u) != 1u || ((UnregisterEventFn)PZ_SLOT(invites, 0x20))(invites, 0ull, 1u) != 0u) {
        return 0x326u;
    }

    /* A written event is accepted (and dropped). */
    if (((EventWriteFn)PZ_SLOT(events, 0x18))(events, NULL, "config", "session", "probe_event", "{}", "{}") != 0) {
        return 0x327u;
    }

    /* Launching a new game is not implemented: explicit failure, recorded. */
    if (((UnimplementedFn)PZ_SLOT(title, 0x20))(title) != E_NOTIMPL_HR) {
        return 0x328u;
    }
    return 0u;
}

/* ---- persistent local storage and package areas (ReVIctory storage.rs, xpackage.rs) -------------------- */

static const GUID kStorageProvider = {0xf4faf4d4u, 0x2d04u, 0x4fceu, {0xb3u, 0xe0u, 0x47u, 0x4au, 0x71u, 0x3au, 0x3eu, 0x84u}};
static const GUID kStorageIface = {0xd29411dfu, 0x0794u, 0x4553u, {0x8bu, 0x27u, 0x95u, 0xfcu, 0x02u, 0xd0u, 0xf7u, 0x5du}};
static const GUID kStorageIface2026 = {0x41a4e10cu, 0x5a7eu, 0x41d9u, {0x8cu, 0x37u, 0x37u, 0xbdu, 0xe6u, 0x2au, 0x07u, 0xd6u}};
static const GUID kPackageProvider = {0xaf406016u, 0xe850u, 0x4aa8u, {0xa8u, 0x8du, 0x2fu, 0x3du, 0xcbu, 0x9du, 0xacu, 0x7eu}};
static const GUID kPackageIface = {0x0b9d556eu, 0xab70u, 0x43f4u, {0xbau, 0xa0u, 0x99u, 0x99u, 0xacu, 0x4cu, 0xb0u, 0x40u}};

typedef PZ_HRESULT(__stdcall* PackageIdFn)(void* self, SIZE_T size, char* buffer);
typedef unsigned char(__stdcall* PackagedFn)(void* self);
typedef PZ_HRESULT(__stdcall* MonitorCreateFn)(void* self, const char* id, unsigned int count, const void* selectors, unsigned int interval,
                                               const void* queue, const void** out);
typedef struct ProgressInfo {
    unsigned long long total_bytes;
    unsigned long long installed_bytes;
    unsigned long long launch_bytes;
    unsigned char launchable;
    unsigned char completed;
} ProgressInfo;
typedef void(__stdcall* ProgressFn)(void* self, const void* monitor, ProgressInfo* out);
typedef unsigned char(__stdcall* PackageUnregisterFn)(void* self, const void* monitor, unsigned long long token, unsigned char wait);
typedef PZ_HRESULT(__stdcall* AvailabilityFn)(void* self, const char* id, unsigned int count, const void* selectors, unsigned int* out);
typedef PZ_HRESULT(__stdcall* OrderFn)(void* self, const char* id, unsigned int count, const void* selectors);
typedef PZ_HRESULT(__stdcall* EstimateFn)(void* self, const char* id, unsigned int count, const void* selectors, unsigned long long* bytes,
                                          unsigned char* confirm);
typedef PZ_HRESULT(__stdcall* InstallFn)(void* self, const char* id, unsigned int count, const void* selectors, unsigned int interval,
                                         unsigned char suppress, AsyncBlock* block);
typedef PZ_HRESULT(__stdcall* MountFn)(void* self, const char* id, AsyncBlock* block);
typedef PZ_HRESULT(__stdcall* MountResultFn)(void* self, AsyncBlock* block, const void** out);
typedef PZ_HRESULT(__stdcall* MountPathFn)(void* self, const void* mount, SIZE_T size, char* buffer);
typedef unsigned char(__stdcall* PackageUninstallFn)(void* self, const char* id);
typedef PZ_HRESULT(__stdcall* EnumerateFn)(void* self, unsigned int kind, unsigned int scope, void* context, const void* callback);

static volatile LONG g_enumerated;

#define NO_PACKAGE_HR ((PZ_HRESULT)0x89245208L)

/* What the test arranges: a data root with a title folder holding 125 bytes (a 100-byte file and a 25-byte
 * file in a subfolder) and a manifest quota of 1,000,000 bytes - unless the command line has the word
 * "fresh": then the title's folder does not exist yet and the run itself must create it (nothing used). */
#define PZ_QUOTA 1048576ull /* 1 MiB: what a manifest asking for SizeMB 1 gives */
#define PZ_USED_BYTES 125ull

typedef struct SpaceInfo {
    unsigned long long available_free;
    unsigned long long total_free;
    unsigned long long used;
    unsigned long long total;
} SpaceInfo;

typedef PZ_HRESULT(__stdcall* StorageSizeFn)(void* self, SIZE_T* out);
typedef PZ_HRESULT(__stdcall* StorageSpaceFn)(void* self, SpaceInfo* out);
typedef PZ_HRESULT(__stdcall* StoragePromptFn)(void* self, unsigned long long bytes, AsyncBlock* block);

static AsyncBlock g_block13, g_block14, g_block15, g_block16, g_block17, g_block18, g_block19;

/* True if the command line has `word`. */
static int CommandLineHas(const WCHAR* word) {
    const WCHAR* c = GetCommandLineW();
    for (; c != NULL && *c != 0; ++c) {
        unsigned i = 0;
        while (word[i] != 0 && c[i] == word[i]) {
            ++i;
        }
        if (word[i] == 0) {
            return 1;
        }
    }
    return 0;
}

/* True if the command line has the word "fresh". */
static int CommandLineIsFresh(void) {
    return CommandLineHas(L"fresh");
}

#ifndef PZ_NO_STORAGE
/* What the probe writes on the storage drive, and where ('?' becomes the drive's letter). */
static const char kStorageFileText[] = "pz persistent local storage probe file";
static WCHAR g_storage_file[] = L"?:\\pz_probe_state.bin";
#endif

static DWORD StepStorage(void) {
    void* storage = NULL;
    void* storage_b = NULL;
    void* back = NULL;
    SIZE_T size = 0;
    SIZE_T used = 0;
    SpaceInfo info;
#ifndef PZ_NO_STORAGE
    unsigned long long expected_used;
    SpaceInfo after;
    HANDLE file;
    DWORD moved = 0;
    DWORD i;
    char read_back[sizeof(kStorageFileText)];
#endif

    /* One object under both of its identifiers. */
    if (g_query(&kStorageProvider, &kStorageIface, &storage) != 0 || storage == NULL ||
        g_query(&kStorageProvider, &kStorageIface2026, &storage_b) != 0 || storage_b != storage) {
        return 0x340u;
    }
    if (((QueryInterfaceFn)PZ_SLOT(storage, 0x00))(storage, &kIidUnknown, &back) != 0 || back != storage ||
        ((QueryInterfaceFn)PZ_SLOT(storage, 0x00))(storage, &kStorageIface2026, &back) != 0 || back != storage ||
        ((QueryInterfaceFn)PZ_SLOT(storage, 0x00))(storage, &kIidOther, &back) != E_NOINTERFACE_HR || back != NULL) {
        return 0x342u;
    }

#ifdef PZ_NO_STORAGE
    /* No data root (or one inside the package): there is no storage, and every method says so. */
    size = 5u;
    if (((StorageSizeFn)PZ_SLOT(storage, 0x18))(storage, &size) != NOT_SUPPORTED_HR || size != 5u ||
        ((StringFn)PZ_SLOT(storage, 0x20))(storage, 16u, g_text, &used) != NOT_SUPPORTED_HR) {
        return 0x343u;
    }
    info.total = 77ull;
    if (((StorageSpaceFn)PZ_SLOT(storage, 0x28))(storage, &info) != NOT_SUPPORTED_HR || info.total != 77ull) {
        return 0x344u;
    }
    if (((StoragePromptFn)PZ_SLOT(storage, 0x30))(storage, 1ull, &g_block13) != 0 ||
        ((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_block13, 0u) != NOT_SUPPORTED_HR ||
        ((UserBlockFn)PZ_SLOT(storage, 0x38))(storage, &g_block13) != NOT_SUPPORTED_HR) {
        return 0x345u;
    }
    return 0u;
#else
    expected_used = CommandLineIsFresh() ? 0ull : PZ_USED_BYTES;

    /* The folder's path is the root of the drive the folder is mounted as: "<letter>:\", four bytes with
     * its terminator. A null size output is refused; a size that does not hold the path fails (E_FAIL)
     * and writes nothing; a null buffer is refused; `used` is optional. */
    size = 0u;
    if (((StorageSizeFn)PZ_SLOT(storage, 0x18))(storage, NULL) != E_INVALIDARG_HR ||
        ((StorageSizeFn)PZ_SLOT(storage, 0x18))(storage, &size) != 0 || size != 4u) {
        return 0x346u;
    }
    g_text[0] = '#';
    used = 99u;
    if (((StringFn)PZ_SLOT(storage, 0x20))(storage, 3u, g_text, &used) != E_FAIL_HR || g_text[0] != '#' || used != 99u ||
        ((StringFn)PZ_SLOT(storage, 0x20))(storage, 64u, NULL, &used) != E_NOBUFFER_HR || used != 99u ||
        ((StringFn)PZ_SLOT(storage, 0x20))(storage, 64u, g_text, &used) != 0 || used != 4u || g_text[0] < 'D' ||
        g_text[0] > 'Z' || g_text[1] != ':' || g_text[2] != '\\' || g_text[3] != '\0' ||
        ((StringFn)PZ_SLOT(storage, 0x20))(storage, 4u, g_text, NULL) != 0 || g_text[1] != ':') {
        return 0x34Au;
    }
    g_storage_file[0] = (WCHAR)g_text[0];

    /* Space: what the folder holds against the manifest's quota; a null output is refused. */
    info.available_free = info.total_free = info.used = info.total = 0ull;
    if (((StorageSpaceFn)PZ_SLOT(storage, 0x28))(storage, NULL) != E_INVALIDARG_HR ||
        ((StorageSpaceFn)PZ_SLOT(storage, 0x28))(storage, &info) != 0 || info.used != expected_used || info.total != PZ_QUOTA ||
        info.total_free != PZ_QUOTA - expected_used || info.available_free == 0ull || info.available_free > info.total_free) {
        return 0x347u;
    }

    /* The path leads to the folder the space is counted in: a file written through it is counted, reads
     * back byte for byte, and is no longer counted once deleted. */
    file = CreateFileW(g_storage_file, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        return 0x34Bu;
    }
    if (!WriteFile(file, kStorageFileText, (DWORD)sizeof(kStorageFileText), &moved, NULL) || moved != sizeof(kStorageFileText)) {
        CloseHandle(file);
        return 0x34Cu;
    }
    CloseHandle(file);
    if (((StorageSpaceFn)PZ_SLOT(storage, 0x28))(storage, &after) != 0 || after.used != expected_used + sizeof(kStorageFileText) ||
        after.total != PZ_QUOTA || after.total_free != PZ_QUOTA - after.used) {
        return 0x34Du;
    }
    file = CreateFileW(g_storage_file, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        return 0x34Eu;
    }
    moved = 0u;
    if (!ReadFile(file, read_back, (DWORD)sizeof(read_back), &moved, NULL) || moved != sizeof(read_back)) {
        CloseHandle(file);
        return 0x34Eu;
    }
    CloseHandle(file);
    for (i = 0u; i < sizeof(read_back); ++i) {
        if (read_back[i] != kStorageFileText[i]) {
            return 0x34Eu;
        }
    }
    if (!DeleteFileW(g_storage_file) || ((StorageSpaceFn)PZ_SLOT(storage, 0x28))(storage, &after) != 0 ||
        after.used != expected_used) {
        return 0x34Fu;
    }

    /* The prompt: nobody to ask; granted when the quota has the room, else declined. */
    if (((StoragePromptFn)PZ_SLOT(storage, 0x30))(storage, info.total_free, &g_block13) != 0 ||
        ((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_block13, 0u) != 0 ||
        ((UserBlockFn)PZ_SLOT(storage, 0x38))(storage, &g_block13) != 0) {
        return 0x348u;
    }
    if (((StoragePromptFn)PZ_SLOT(storage, 0x30))(storage, info.total_free + 1ull, &g_block14) != 0 ||
        ((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_block14, 0u) != E_ABORT_HR ||
        ((UserBlockFn)PZ_SLOT(storage, 0x38))(storage, &g_block14) != E_ABORT_HR) {
        return 0x349u;
    }
    return 0u;
#endif
}

/* The title's id as eight upper-case hex digits: the package identifier. */
#ifdef PZ_SERIES_S
#define PZ_EXPECTED_PACKAGE_ID "5A0000C3"
#else
#define PZ_EXPECTED_PACKAGE_ID "5A000001"
#endif

static void __stdcall EnumerateNever(const void* details, void* context) {
    (void)details;
    (void)context;
    g_enumerated = 1;
}

static DWORD StepPackage(void) {
    void* package = NULL;
    void* back = NULL;
    const void* monitor = NULL;
    const void* monitor2 = NULL;
    const void* mount = NULL;
    char id[40];
    char other[9] = "00000000";
    SIZE_T i;
    unsigned long long tok = 0;
    unsigned long long bytes = 55ull;
    unsigned int availability = 9u;
    unsigned char confirm = 1u;
    ProgressInfo progress;

    if (g_query(&kPackageProvider, &kPackageIface, &package) != 0 || package == NULL) {
        return 0x360u;
    }
    if (((QueryInterfaceFn)PZ_SLOT(package, 0x00))(package, &kIidUnknown, &back) != 0 || back != package ||
        ((QueryInterfaceFn)PZ_SLOT(package, 0x00))(package, &kPackageIface, &back) != 0 || back != package ||
        ((QueryInterfaceFn)PZ_SLOT(package, 0x00))(package, &kIidOther, &back) != E_NOINTERFACE_HR || back != NULL) {
        return 0x361u;
    }

    /* The package identifier is the title id; a buffer one byte short is refused and left alone. */
    for (i = 0; i < sizeof(id); ++i) {
        id[i] = 'x';
    }
    if (((PackageIdFn)PZ_SLOT(package, 0x18))(package, 33u, id) != 0 || !StringIs(id, PZ_EXPECTED_PACKAGE_ID) ||
        ((PackageIdFn)PZ_SLOT(package, 0x18))(package, 8u, other) != E_NOBUFFER_HR || !StringIs(other, "00000000")) {
        return 0x362u;
    }
    if (((PackagedFn)PZ_SLOT(package, 0x20))(package) != 1u) {
        return 0x363u;
    }

    /* A monitor of the installation: complete and launchable, one size for everything. */
    if (((MonitorCreateFn)PZ_SLOT(package, 0x28))(package, other, 0u, NULL, 100u, NULL, &monitor) != NO_PACKAGE_HR || monitor != NULL ||
        ((MonitorCreateFn)PZ_SLOT(package, 0x28))(package, NULL, 0u, NULL, 100u, NULL, &monitor) != NO_PACKAGE_HR ||
        ((MonitorCreateFn)PZ_SLOT(package, 0x28))(package, id, 0u, NULL, 100u, NULL, &monitor) != 0 || monitor == NULL ||
        ((MonitorCreateFn)PZ_SLOT(package, 0x28))(package, id, 0u, NULL, 100u, NULL, &monitor2) != 0 || monitor2 != monitor) {
        return 0x364u;
    }
    progress.total_bytes = 0ull;
    progress.installed_bytes = 1ull;
    progress.launch_bytes = 2ull;
    progress.launchable = 0u;
    progress.completed = 0u;
    ((ProgressFn)PZ_SLOT(package, 0x38))(package, monitor, &progress);
    if (progress.total_bytes == 0ull || progress.installed_bytes != progress.total_bytes || progress.launch_bytes != progress.total_bytes ||
        progress.launchable != 1u || progress.completed != 1u) {
        return 0x365u;
    }
    progress.total_bytes = 7ull;
    ((ProgressFn)PZ_SLOT(package, 0x38))(package, &g_block13, &progress); /* not a monitor: untouched */
    if (progress.total_bytes != 7ull) {
        return 0x366u;
    }
    if (((RegisterEventFn)PZ_SLOT(package, 0x48))(package, (void*)monitor, NULL, NULL, &tok) != 0 || tok == 0ull ||
        ((RegisterEventFn)PZ_SLOT(package, 0x48))(package, (void*)monitor, NULL, NULL, NULL) != E_INVALIDARG_HR ||
        ((PackageUnregisterFn)PZ_SLOT(package, 0x50))(package, monitor, tok, 1u) != 1u ||
        ((PackageUnregisterFn)PZ_SLOT(package, 0x50))(package, monitor, 0ull, 1u) != 0u) {
        return 0x367u;
    }
    ((CloseFn)PZ_SLOT(package, 0x30))(package, (void*)monitor);

    /* Every chunk is ready; nothing to download; the install order cannot change anything. */
    if (((AvailabilityFn)PZ_SLOT(package, 0x60))(package, id, 0u, NULL, &availability) != 0 || availability != 0u ||
        ((AvailabilityFn)PZ_SLOT(package, 0x60))(package, other, 0u, NULL, &availability) != NO_PACKAGE_HR ||
        ((OrderFn)PZ_SLOT(package, 0x70))(package, id, 0u, NULL) != 0 || ((OrderFn)PZ_SLOT(package, 0x70))(package, other, 0u, NULL) != NO_PACKAGE_HR) {
        return 0x368u;
    }
    if (((EstimateFn)PZ_SLOT(package, 0x90))(package, id, 0u, NULL, &bytes, &confirm) != 0 || bytes != 0ull || confirm != 0u ||
        ((EstimateFn)PZ_SLOT(package, 0x90))(package, other, 0u, NULL, &bytes, &confirm) != NO_PACKAGE_HR) {
        return 0x369u;
    }

    /* Installing chunks is over at once; its result is the monitor. */
    if (((InstallFn)PZ_SLOT(package, 0x80))(package, id, 0u, NULL, 100u, 0u, &g_block15) != 0 ||
        ((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_block15, 0u) != 0 ||
        ((MountResultFn)PZ_SLOT(package, 0x88))(package, &g_block15, NULL) != E_INVALIDARG_HR ||
        ((MountResultFn)PZ_SLOT(package, 0x88))(package, &g_block15, &monitor2) != 0 || monitor2 != monitor) {
        return 0x36Au;
    }
    if (((InstallFn)PZ_SLOT(package, 0x80))(package, other, 0u, NULL, 100u, 0u, &g_block16) != 0 ||
        ((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_block16, 0u) != NO_PACKAGE_HR ||
        ((MountResultFn)PZ_SLOT(package, 0x88))(package, &g_block16, &monitor2) != NO_PACKAGE_HR) {
        return 0x36Bu;
    }

    /* No other package: nothing to mount, nothing to uninstall, no mount handle to look at. */
    if (((MountFn)PZ_SLOT(package, 0x128))(package, other, &g_block17) != 0 ||
        ((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_block17, 0u) != NO_PACKAGE_HR ||
        ((MountResultFn)PZ_SLOT(package, 0x130))(package, &g_block17, &mount) != NO_PACKAGE_HR || mount != NULL) {
        return 0x36Cu;
    }
    if (((MountPathFn)PZ_SLOT(package, 0xc8))(package, NULL, 64u, g_text) != E_INVALIDARG_HR ||
        ((PackageUninstallFn)PZ_SLOT(package, 0x110))(package, other) != 0u) {
        return 0x36Du;
    }
    ((CloseFn)PZ_SLOT(package, 0xd0))(package, NULL);

    /* Enumeration: content packages complete with nothing (the callback never runs); a bad kind or a
     * missing callback is refused; the game kind would list the title's own package and is a gap. */
    g_enumerated = 0;
    if (((EnumerateFn)PZ_SLOT(package, 0x138))(package, 1u, 0u, NULL, (const void*)&EnumerateNever) != 0 ||
        ((EnumerateFn)PZ_SLOT(package, 0x138))(package, 1u, 0u, NULL, NULL) != E_INVALIDARG_HR ||
        ((EnumerateFn)PZ_SLOT(package, 0x138))(package, 2u, 0u, NULL, (const void*)&EnumerateNever) != E_INVALIDARG_HR ||
        ((EnumerateFn)PZ_SLOT(package, 0x138))(package, 0u, 0u, NULL, (const void*)&EnumerateNever) != E_NOTIMPL_HR || g_enumerated != 0) {
        return 0x36Eu;
    }

    /* Removing chunks is not implemented: explicit failure, recorded. */
    if (((OrderFn)PZ_SLOT(package, 0x98))(package, id, 0u, NULL) != E_NOTIMPL_HR) {
        return 0x36Fu;
    }
    return 0u;
}

/* ---- game saves (ReVIctory xgamesave.rs) ---------------------------------------------------------------- */

static const GUID kSaveProvider = {0x704c3f58u, 0xe629u, 0x4cc2u, {0xb1u, 0x97u, 0x30u, 0x51u, 0x1bu, 0x99u, 0x6fu, 0xe2u}};
static const GUID kSaveIface2026 = {0x1bfff3afu, 0xf14au, 0x40a3u, {0x8eu, 0x35u, 0x9au, 0xdau, 0x90u, 0x65u, 0x93u, 0xf9u}};

#define SAVE_BAD_NAME_HR ((PZ_HRESULT)0x80830001L)
#define SAVE_NO_ACCESS_HR ((PZ_HRESULT)0x80830002L)
#define SAVE_TOO_BIG_HR ((PZ_HRESULT)0x80830005L)
#define SAVE_SMALL_HR ((PZ_HRESULT)0x80830007L)
#define SAVE_NO_BLOB_HR ((PZ_HRESULT)0x80830008L)
#define SAVE_QUOTA 268435456ull /* 256 MiB: the documented allowance per user and title */
#define SAVE_MAX_UPDATE (16u * 1024u * 1024u)

typedef struct SaveContainerInfo {
    const char* name;
    const char* display_name;
    unsigned int blob_count;
    unsigned long long total_size;
    long long last_modified;
    unsigned char needs_sync;
} SaveContainerInfo;
typedef struct SaveBlobInfo {
    const char* name;
    unsigned int size;
} SaveBlobInfo;
typedef unsigned char(__stdcall* SaveContainerCb)(const SaveContainerInfo* info, void* context);
typedef unsigned char(__stdcall* SaveBlobCb)(const SaveBlobInfo* info, void* context);

typedef PZ_HRESULT(__stdcall* SaveInitFn)(void* self, const void* user, const char* config, unsigned char sync, AsyncBlock* block);
typedef PZ_HRESULT(__stdcall* SaveResultOutFn)(void* self, AsyncBlock* block, void* out);
typedef void(__stdcall* SaveCloseFn)(void* self, const void* handle);
typedef PZ_HRESULT(__stdcall* SaveProviderBlockFn)(void* self, const void* provider, AsyncBlock* block);
typedef PZ_HRESULT(__stdcall* SaveDeleteFn)(void* self, const void* provider, const char* name, AsyncBlock* block);
typedef PZ_HRESULT(__stdcall* SaveInfoFn)(void* self, const void* provider, const char* name, void* context, SaveContainerCb callback);
typedef PZ_HRESULT(__stdcall* SaveEnumFn)(void* self, const void* provider, void* context, SaveContainerCb callback);
typedef PZ_HRESULT(__stdcall* SaveCreateContainerFn)(void* self, const void* provider, const char* name, const void** out);
typedef PZ_HRESULT(__stdcall* SaveBlobsFn)(void* self, const void* container, const char* prefix, void* context, SaveBlobCb callback);
typedef PZ_HRESULT(__stdcall* SaveReadFn)(void* self, const void* container, const char* const* names, unsigned int* count, SIZE_T size,
                                          unsigned char* buffer);
typedef PZ_HRESULT(__stdcall* SaveReadAsyncFn)(void* self, const void* container, const char* const* names, unsigned int count,
                                               AsyncBlock* block);
typedef PZ_HRESULT(__stdcall* SaveReadResultFn)(void* self, AsyncBlock* block, SIZE_T size, unsigned char* buffer, unsigned int* count);
typedef PZ_HRESULT(__stdcall* SaveCreateUpdateFn)(void* self, const void* container, const char* display, const void** out);
typedef PZ_HRESULT(__stdcall* SaveWriteFn)(void* self, const void* update, const char* name, const void* data, SIZE_T size);
typedef PZ_HRESULT(__stdcall* SaveDeleteBlobFn)(void* self, const void* update, const char* name);
typedef PZ_HRESULT(__stdcall* SaveSubmitFn)(void* self, const void* update, AsyncBlock* block);

static AsyncBlock g_gs_blocks[96];
static unsigned int g_gs_next;
static void* g_save;                /* the game-save object */
static const void* g_user_handle;   /* set by StepUser */

static AsyncBlock* GsBlock(void) {
    return &g_gs_blocks[g_gs_next < 96u ? g_gs_next++ : 95u];
}

/* An async call started with `start` on `b`: the status it ended with (`start` itself if it was refused). */
static PZ_HRESULT GsEnd(PZ_HRESULT start, AsyncBlock* b) {
    if (start != 0) {
        return start;
    }
    return ((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, b, 0u);
}

/* The provider of `config` (0x20 / 0x28); the result call must say what the status said. */
static PZ_HRESULT GsInit(const void* user, const char* config, const void** provider) {
    AsyncBlock* b = GsBlock();
    void* out = NULL;
    PZ_HRESULT hr = GsEnd(((SaveInitFn)PZ_SLOT(g_save, 0x20))(g_save, user, config, 0u, b), b);
    PZ_HRESULT r = ((SaveResultOutFn)PZ_SLOT(g_save, 0x28))(g_save, b, &out);
    *provider = NULL;
    if (r != hr) {
        return (PZ_HRESULT)0x7FFF0001L;
    }
    if (hr == 0) {
        *provider = out;
    }
    return hr;
}

static PZ_HRESULT GsQuota(const void* provider, long long* left) {
    AsyncBlock* b = GsBlock();
    long long out = -1;
    PZ_HRESULT hr = GsEnd(((SaveProviderBlockFn)PZ_SLOT(g_save, 0x40))(g_save, provider, b), b);
    PZ_HRESULT r = ((SaveResultOutFn)PZ_SLOT(g_save, 0x48))(g_save, b, &out);
    if (r != hr) {
        return (PZ_HRESULT)0x7FFF0001L;
    }
    if (hr == 0) {
        *left = out;
    }
    return hr;
}

static PZ_HRESULT GsDelete(const void* provider, const char* name) {
    AsyncBlock* b = GsBlock();
    PZ_HRESULT hr = GsEnd(((SaveDeleteFn)PZ_SLOT(g_save, 0x58))(g_save, provider, name, b), b);
    PZ_HRESULT r = ((UserBlockFn)PZ_SLOT(g_save, 0x60))(g_save, b);
    return r != hr ? (PZ_HRESULT)0x7FFF0001L : hr;
}

#ifndef PZ_NO_STORAGE

static int GsMemIs(const void* a, const void* b, SIZE_T n) {
    const unsigned char* x = (const unsigned char*)a;
    const unsigned char* y = (const unsigned char*)b;
    SIZE_T i;
    for (i = 0; i < n; ++i) {
        if (x[i] != y[i]) {
            return 0;
        }
    }
    return 1;
}

static PZ_HRESULT GsSubmit(const void* update) {
    AsyncBlock* b = GsBlock();
    PZ_HRESULT hr = GsEnd(((SaveSubmitFn)PZ_SLOT(g_save, 0xe0))(g_save, update, b), b);
    PZ_HRESULT r = ((UserBlockFn)PZ_SLOT(g_save, 0xe8))(g_save, b);
    return r != hr ? (PZ_HRESULT)0x7FFF0001L : hr;
}

/* What the callbacks record. */
typedef struct ContainerRec {
    char name[48];
    char display[24];
    unsigned int blobs;
    unsigned long long total;
    long long modified;
    unsigned char needs_sync;
} ContainerRec;
typedef struct BlobRec {
    char name[48];
    unsigned int size;
} BlobRec;
static ContainerRec g_crec[8];
static unsigned int g_ncrec;
static BlobRec g_brec[8];
static unsigned int g_nbrec;

static void GsCopy(char* to, SIZE_T cap, const char* from) {
    SIZE_T i = 0;
    while (from[i] != '\0' && i + 1u < cap) {
        to[i] = from[i];
        ++i;
    }
    to[i] = '\0';
}

/* `context` (when not NULL) is the number of records after which it asks for no more. */
static unsigned char __stdcall OnSaveContainer(const SaveContainerInfo* info, void* context) {
    if (g_ncrec < 8u) {
        ContainerRec* r = &g_crec[g_ncrec];
        GsCopy(r->name, sizeof(r->name), info->name);
        GsCopy(r->display, sizeof(r->display), info->display_name);
        r->blobs = info->blob_count;
        r->total = info->total_size;
        r->modified = info->last_modified;
        r->needs_sync = info->needs_sync;
    }
    ++g_ncrec;
    return (unsigned char)(context == NULL || g_ncrec < *(const unsigned int*)context);
}

static unsigned char __stdcall OnSaveBlob(const SaveBlobInfo* info, void* context) {
    if (g_nbrec < 8u) {
        GsCopy(g_brec[g_nbrec].name, sizeof(g_brec[g_nbrec].name), info->name);
        g_brec[g_nbrec].size = info->size;
    }
    ++g_nbrec;
    return (unsigned char)(context == NULL || g_nbrec < *(const unsigned int*)context);
}

static unsigned char g_gs_a1[300], g_gs_b1[40], g_gs_a2[64], g_gs_c2[5], g_gs_h[3];
static unsigned char g_gs_buf[2048];
static const char kGsSlot[] = "pz_probe/slot_1";
static const char kGsDisplay[] = "Probe slot";
/* A blob name that would escape if it ever reached a file name: it is only stored in the manifest. */
static const char kGsHostile[] = "..\\..\\evil:stream/..\\x";

static void GsFill(void) {
    unsigned int i;
    for (i = 0; i < sizeof(g_gs_a1); ++i) {
        g_gs_a1[i] = (unsigned char)(i * 7u + 1u);
    }
    for (i = 0; i < sizeof(g_gs_b1); ++i) {
        g_gs_b1[i] = (unsigned char)(0xB0u + i);
    }
    for (i = 0; i < sizeof(g_gs_a2); ++i) {
        g_gs_a2[i] = (unsigned char)(0xA2u ^ i);
    }
    for (i = 0; i < sizeof(g_gs_c2); ++i) {
        g_gs_c2[i] = (unsigned char)(i + 1u);
    }
    g_gs_h[0] = 1u;
    g_gs_h[1] = 2u;
    g_gs_h[2] = 3u;
}

/* Blob `i` of a read result in `buf` (`size` bytes long): its name, size and data, with every pointer
 * inside the buffer. */
static int GsBlobIs(const unsigned char* buf, SIZE_T size, unsigned int i, const char* name, const void* data, unsigned int len) {
    const char* n = *(const char* const*)(buf + i * 24u);
    unsigned int got = *(const unsigned int*)(buf + i * 24u + 8u);
    const unsigned char* d = *(const unsigned char* const*)(buf + i * 24u + 16u);
    return n >= (const char*)buf && n < (const char*)buf + size && d >= buf && d <= buf + size && StringIs(n, name) && got == len &&
           (const unsigned char*)d + len <= buf + size && GsMemIs(d, data, len);
}

/* The state both runs leave: container "CON" (blob k) and the probe container with the blobs of the
 * second update. Anything else, or any other bytes, is a failing step. */
static DWORD GsVerifyFinal(const void* provider) {
    const void* c = NULL;
    unsigned int count = 0;
    unsigned int zero = 0;
    g_ncrec = 0;
    if (((SaveEnumFn)PZ_SLOT(g_save, 0x70))(g_save, provider, NULL, &OnSaveContainer) != 0 || g_ncrec != 2u ||
        !StringIs(g_crec[0].name, "CON") || g_crec[0].blobs != 1u || g_crec[0].total != 10ull || !StringIs(g_crec[1].name, kGsSlot) ||
        !StringIs(g_crec[1].display, kGsDisplay) || g_crec[1].blobs != 4u || g_crec[1].total != 72ull || g_crec[1].needs_sync != 0u ||
        g_crec[1].modified <= 0) {
        return 0x3A0u;
    }
    if (((SaveCreateContainerFn)PZ_SLOT(g_save, 0x80))(g_save, provider, kGsSlot, &c) != 0 || c == NULL) {
        return 0x3A1u;
    }
    zero = 0u;
    if (((SaveReadFn)PZ_SLOT(g_save, 0xa0))(g_save, c, NULL, &zero, sizeof(g_gs_buf), g_gs_buf) != 0 || zero != 4u ||
        !GsBlobIs(g_gs_buf, sizeof(g_gs_buf), 0u, kGsHostile, g_gs_h, 3u) || !GsBlobIs(g_gs_buf, sizeof(g_gs_buf), 1u, "a", g_gs_a2, 64u) ||
        !GsBlobIs(g_gs_buf, sizeof(g_gs_buf), 2u, "c", g_gs_c2, 5u) || !GsBlobIs(g_gs_buf, sizeof(g_gs_buf), 3u, "zero", g_gs_buf, 0u)) {
        return 0x3A2u;
    }
    count = 1u;
    {
        const char* gone[1];
        gone[0] = "b";
        if (((SaveReadFn)PZ_SLOT(g_save, 0xa0))(g_save, c, gone, &count, sizeof(g_gs_buf), g_gs_buf) != SAVE_NO_BLOB_HR || count != 1u) {
            return 0x3A3u;
        }
    }
    ((SaveCloseFn)PZ_SLOT(g_save, 0x88))(g_save, c);
    return 0u;
}

/* Run with the word "locked": the host holds the folder the next version would be staged in, so the
 * submit cannot be made. It must fail, say so, and leave the saves exactly as they were. */
static DWORD GsLocked(const void* provider) {
    const void* c = NULL;
    const void* u = NULL;
    DWORD step = GsVerifyFinal(provider);
    if (step != 0u) {
        return step;
    }
    if (((SaveCreateContainerFn)PZ_SLOT(g_save, 0x80))(g_save, provider, kGsSlot, &c) != 0 ||
        ((SaveCreateUpdateFn)PZ_SLOT(g_save, 0xb8))(g_save, c, NULL, &u) != 0 ||
        ((SaveWriteFn)PZ_SLOT(g_save, 0xc8))(g_save, u, "zzz", g_gs_h, 3u) != 0 ||
        ((SaveWriteFn)PZ_SLOT(g_save, 0xc8))(g_save, u, "a", g_gs_a1, 300u) != 0) {
        return 0x3B0u;
    }
    if (GsSubmit(u) != SAVE_NO_ACCESS_HR) {
        return 0x3B1u;
    }
    ((SaveCloseFn)PZ_SLOT(g_save, 0xc0))(g_save, u);
    ((SaveCloseFn)PZ_SLOT(g_save, 0x88))(g_save, c);
    return GsVerifyFinal(provider) != 0u ? 0x3B2u : 0u;
}

/* Run by the builds with a data root: the whole flow of the file header. */
static DWORD GsStored(void) {
    const void* provider = NULL;
    const void* provider2 = NULL;
    const void* c = NULL;
    const void* c2 = NULL;
    const void* u = NULL;
    unsigned int count;
    unsigned int limit;
    const char* names[2];
    long long q0 = -1;
    long long q1 = -1;
    static const char* const hostile_containers[] = {"../evil", "a/../b", "evil/..", "..", "a\\b", "c:evil", "con:", "x/y.", "a b",
                                                     "", "pz_probe/../../x", "a//..//b"};
    unsigned int i;
    DWORD step;
    int again = CommandLineHas(L"again");
    int fresh = CommandLineIsFresh();
    int pre_existing;
    unsigned char* big;

    GsFill();
    /* The one user only; an overlong configuration id is refused; the same configuration is the same folder. */
    if (GsInit(NULL, "x", &provider) != E_INVALIDARG_HR || provider != NULL || GsInit(g_text, "x", &provider) != E_INVALIDARG_HR) {
        return 0x386u;
    }
    if (GsInit(g_user_handle, "default", &provider) != 0 || provider == NULL || GsInit(g_user_handle, "../../escape", &provider2) != 0 ||
        provider2 == NULL || provider2 == provider) {
        return 0x387u;
    }
    /* Nothing is stored in the other configuration, whatever its name looks like. */
    g_ncrec = 0;
    if (((SaveEnumFn)PZ_SLOT(g_save, 0x70))(g_save, provider2, NULL, &OnSaveContainer) != 0 || g_ncrec != 0u) {
        return 0x388u;
    }

    /* Names that could escape the saves folder are refused wherever a container name is taken. */
    for (i = 0; i < sizeof(hostile_containers) / sizeof(hostile_containers[0]); ++i) {
        c = NULL;
        g_ncrec = 0;
        if (((SaveCreateContainerFn)PZ_SLOT(g_save, 0x80))(g_save, provider, hostile_containers[i], &c) != SAVE_BAD_NAME_HR || c != NULL ||
            GsDelete(provider, hostile_containers[i]) != SAVE_BAD_NAME_HR ||
            ((SaveInfoFn)PZ_SLOT(g_save, 0x68))(g_save, provider, hostile_containers[i], NULL, &OnSaveContainer) != SAVE_BAD_NAME_HR ||
            g_ncrec != 0u) {
            return 0x389u;
        }
    }

    /* What an earlier run of the same data root left (see the file header): nothing, or exactly the final state. */
    g_ncrec = 0;
    if (((SaveEnumFn)PZ_SLOT(g_save, 0x70))(g_save, provider, NULL, &OnSaveContainer) != 0) {
        return 0x38Au;
    }
    if (again && g_ncrec == 0u) {
        return 0x38Bu; /* "again": the first run's saves must be here */
    }
    if (fresh && g_ncrec != 0u) {
        return 0x38Cu;
    }
    if (g_ncrec != 0u) {
        step = GsVerifyFinal(provider);
        if (step != 0u) {
            return step;
        }
    }
    if (CommandLineHas(L"locked")) {
        return GsLocked(provider);
    }
    pre_existing = g_ncrec != 0u;
    if (GsQuota(provider, &q0) != 0 || q0 <= 0 || (unsigned long long)q0 > SAVE_QUOTA) {
        return 0x38Du;
    }

    /* First update: two blobs, a name that would escape as a blob name, and an empty blob (and no "c", which an earlier run left). */
    if (((SaveCreateContainerFn)PZ_SLOT(g_save, 0x80))(g_save, provider, kGsSlot, &c) != 0 || c == NULL ||
        ((SaveCreateUpdateFn)PZ_SLOT(g_save, 0xb8))(g_save, c, kGsDisplay, &u) != 0 || u == NULL) {
        return 0x38Eu;
    }
    if (((SaveWriteFn)PZ_SLOT(g_save, 0xc8))(g_save, u, "a", g_gs_a1, sizeof(g_gs_a1)) != 0 ||
        ((SaveWriteFn)PZ_SLOT(g_save, 0xc8))(g_save, u, "b", g_gs_b1, sizeof(g_gs_b1)) != 0 ||
        ((SaveWriteFn)PZ_SLOT(g_save, 0xc8))(g_save, u, kGsHostile, g_gs_h, sizeof(g_gs_h)) != 0 ||
        ((SaveWriteFn)PZ_SLOT(g_save, 0xc8))(g_save, u, "zero", NULL, 0u) != 0 ||
        ((SaveDeleteBlobFn)PZ_SLOT(g_save, 0xd0))(g_save, u, "c") != 0) { /* what a run before left: the same start */
        return 0x38Fu;
    }
    if (((SaveWriteFn)PZ_SLOT(g_save, 0xc8))(g_save, u, "", g_gs_h, 3u) != E_INVALIDARG_HR ||
        ((SaveWriteFn)PZ_SLOT(g_save, 0xc8))(g_save, u, "n", NULL, 5u) != E_INVALIDARG_HR ||
        ((SaveWriteFn)PZ_SLOT(g_save, 0xc8))(g_save, NULL, "n", g_gs_h, 3u) != E_INVALIDARG_HR ||
        ((SaveWriteFn)PZ_SLOT(g_save, 0xc8))(g_save, u, "big", g_gs_buf, SAVE_MAX_UPDATE + 1u) != SAVE_TOO_BIG_HR ||
        ((SaveDeleteBlobFn)PZ_SLOT(g_save, 0xd0))(g_save, u, "") != E_INVALIDARG_HR ||
        ((SaveDeleteBlobFn)PZ_SLOT(g_save, 0xd0))(g_save, NULL, "a") != E_INVALIDARG_HR) {
        return 0x390u;
    }
    if (GsSubmit(NULL) != E_INVALIDARG_HR || GsSubmit(u) != 0) {
        return 0x391u;
    }
    ((SaveCloseFn)PZ_SLOT(g_save, 0xc0))(g_save, u);
    u = NULL;
    if (GsQuota(provider, &q1) != 0 || q1 >= q0 || (q0 == (long long)SAVE_QUOTA && !pre_existing && q1 != q0 - 343ll)) {
        return 0x392u; /* what was stored is no longer available: 300 + 40 + 3 + 0 bytes on a quota of 256 MiB (if the disk allows it) */
    }

    /* Enumeration: the container, then its blobs in name order, by prefix, and stopping when asked. */
    g_ncrec = 0;
    names[0] = kGsSlot;
    if (((SaveInfoFn)PZ_SLOT(g_save, 0x68))(g_save, provider, kGsSlot, NULL, &OnSaveContainer) != 0 || g_ncrec != 1u ||
        !StringIs(g_crec[0].name, kGsSlot) || !StringIs(g_crec[0].display, kGsDisplay) || g_crec[0].blobs != 4u || g_crec[0].total != 343ull ||
        g_crec[0].needs_sync != 0u || g_crec[0].modified <= 0) {
        return 0x393u;
    }
    g_ncrec = 0;
    if (((SaveInfoFn)PZ_SLOT(g_save, 0x68))(g_save, provider, "pz_probe/none", NULL, &OnSaveContainer) != 0 || g_ncrec != 0u) {
        return 0x394u; /* a container that is not there is no error: the callback just does not run */
    }
    g_nbrec = 0;
    if (((SaveBlobsFn)PZ_SLOT(g_save, 0x98))(g_save, c, NULL, NULL, &OnSaveBlob) != 0 || g_nbrec != 4u || !StringIs(g_brec[0].name, kGsHostile) ||
        g_brec[0].size != 3u || !StringIs(g_brec[1].name, "a") || g_brec[1].size != 300u || !StringIs(g_brec[2].name, "b") ||
        g_brec[2].size != 40u || !StringIs(g_brec[3].name, "zero") || g_brec[3].size != 0u) {
        return 0x395u;
    }
    g_nbrec = 0;
    limit = 2u;
    if (((SaveBlobsFn)PZ_SLOT(g_save, 0x98))(g_save, c, "", &limit, &OnSaveBlob) != 0 || g_nbrec != 2u) {
        return 0x396u;
    }
    g_nbrec = 0;
    if (((SaveBlobsFn)PZ_SLOT(g_save, 0x98))(g_save, c, "a", NULL, &OnSaveBlob) != 0 || g_nbrec != 1u || !StringIs(g_brec[0].name, "a") ||
        ((SaveBlobsFn)PZ_SLOT(g_save, 0x98))(g_save, c, "zz", NULL, &OnSaveBlob) != 0 || g_nbrec != 1u ||
        ((SaveBlobsFn)PZ_SLOT(g_save, 0x98))(g_save, c, "a", NULL, NULL) != E_INVALIDARG_HR ||
        ((SaveBlobsFn)PZ_SLOT(g_save, 0x98))(g_save, NULL, "a", NULL, &OnSaveBlob) != E_INVALIDARG_HR) {
        return 0x397u;
    }

    /* Read back exact bytes, in the order asked; a buffer too small and a name that is not there are errors. */
    names[0] = "b";
    names[1] = "a";
    count = 2u;
    if (((SaveReadFn)PZ_SLOT(g_save, 0xa0))(g_save, c, names, &count, sizeof(g_gs_buf), g_gs_buf) != 0 || count != 2u ||
        !GsBlobIs(g_gs_buf, sizeof(g_gs_buf), 0u, "b", g_gs_b1, 40u) || !GsBlobIs(g_gs_buf, sizeof(g_gs_buf), 1u, "a", g_gs_a1, 300u)) {
        return 0x398u;
    }
    count = 2u;
    if (((SaveReadFn)PZ_SLOT(g_save, 0xa0))(g_save, c, names, &count, 100u, g_gs_buf) != SAVE_SMALL_HR || count != 2u) {
        return 0x399u;
    }
    names[1] = "nope";
    count = 2u;
    if (((SaveReadFn)PZ_SLOT(g_save, 0xa0))(g_save, c, names, &count, sizeof(g_gs_buf), g_gs_buf) != SAVE_NO_BLOB_HR || count != 2u ||
        ((SaveReadFn)PZ_SLOT(g_save, 0xa0))(g_save, c, names, NULL, sizeof(g_gs_buf), g_gs_buf) != E_INVALIDARG_HR) {
        return 0x39Au;
    }
    {
        AsyncBlock* b = GsBlock();
        unsigned int got = 7u;
        unsigned char small_buf[16];
        names[0] = "a";
        names[1] = kGsHostile;
        if (GsEnd(((SaveReadAsyncFn)PZ_SLOT(g_save, 0xa8))(g_save, c, names, 2u, b), b) != 0 ||
            ((SaveReadResultFn)PZ_SLOT(g_save, 0xb0))(g_save, b, sizeof(small_buf), small_buf, &got) != SAVE_SMALL_HR || got != 7u ||
            ((SaveReadResultFn)PZ_SLOT(g_save, 0xb0))(g_save, b, sizeof(g_gs_buf), g_gs_buf, &got) != 0 || got != 2u ||
            !GsBlobIs(g_gs_buf, sizeof(g_gs_buf), 0u, "a", g_gs_a1, 300u) || !GsBlobIs(g_gs_buf, sizeof(g_gs_buf), 1u, kGsHostile, g_gs_h, 3u)) {
            return 0x39Bu;
        }
        b = GsBlock();
        names[0] = "nope";
        if (GsEnd(((SaveReadAsyncFn)PZ_SLOT(g_save, 0xa8))(g_save, c, names, 1u, b), b) != SAVE_NO_BLOB_HR ||
            ((SaveReadResultFn)PZ_SLOT(g_save, 0xb0))(g_save, b, sizeof(g_gs_buf), g_gs_buf, &got) != SAVE_NO_BLOB_HR) {
            return 0x39Cu;
        }
    }

    /* A container that is made and deleted again: gone, and deleting it twice is no error. */
    if (((SaveCreateContainerFn)PZ_SLOT(g_save, 0x80))(g_save, provider, "pz_probe/tmp", &c2) != 0 ||
        ((SaveCreateUpdateFn)PZ_SLOT(g_save, 0xb8))(g_save, c2, "temporary", &u) != 0 ||
        ((SaveWriteFn)PZ_SLOT(g_save, 0xc8))(g_save, u, "t", g_gs_h, 1u) != 0 || GsSubmit(u) != 0) {
        return 0x39Du;
    }
    ((SaveCloseFn)PZ_SLOT(g_save, 0xc0))(g_save, u);
    u = NULL;
    g_ncrec = 0;
    if (((SaveInfoFn)PZ_SLOT(g_save, 0x68))(g_save, provider, "pz_probe/tmp", NULL, &OnSaveContainer) != 0 || g_ncrec != 1u ||
        !StringIs(g_crec[0].display, "temporary") || GsDelete(provider, "pz_probe/tmp") != 0 || GsDelete(provider, "pz_probe/tmp") != 0) {
        return 0x39Eu;
    }
    g_ncrec = 0;
    g_nbrec = 0;
    if (((SaveInfoFn)PZ_SLOT(g_save, 0x68))(g_save, provider, "pz_probe/tmp", NULL, &OnSaveContainer) != 0 || g_ncrec != 0u ||
        ((SaveBlobsFn)PZ_SLOT(g_save, 0x98))(g_save, c2, NULL, NULL, &OnSaveBlob) != 0 || g_nbrec != 0u) {
        return 0x39Fu;
    }
    ((SaveCloseFn)PZ_SLOT(g_save, 0x88))(g_save, c2);

    /* Second update: replace one blob, delete another, add one; the display name stays. */
    if (((SaveCreateUpdateFn)PZ_SLOT(g_save, 0xb8))(g_save, c, NULL, &u) != 0 ||
        ((SaveWriteFn)PZ_SLOT(g_save, 0xc8))(g_save, u, "a", g_gs_a2, sizeof(g_gs_a2)) != 0 ||
        ((SaveDeleteBlobFn)PZ_SLOT(g_save, 0xd0))(g_save, u, "b") != 0 ||
        ((SaveWriteFn)PZ_SLOT(g_save, 0xc8))(g_save, u, "c", g_gs_c2, sizeof(g_gs_c2)) != 0 || GsSubmit(u) != 0) {
        return 0x3A4u;
    }
    ((SaveCloseFn)PZ_SLOT(g_save, 0xc0))(g_save, u);
    u = NULL;

    /* An update that is never submitted leaves nothing, and one past 16 MiB is refused as a whole: two
     * blobs of 9 MiB do not fit (replacing a blob of the same update does not count twice). */
    big = (unsigned char*)VirtualAlloc(NULL, 9u * 1024u * 1024u, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (big == NULL) {
        return 0x3A5u;
    }
    if (((SaveCreateUpdateFn)PZ_SLOT(g_save, 0xb8))(g_save, c, "dropped", &u) != 0 ||
        ((SaveWriteFn)PZ_SLOT(g_save, 0xc8))(g_save, u, "big1", big, 9u * 1024u * 1024u) != 0 ||
        ((SaveWriteFn)PZ_SLOT(g_save, 0xc8))(g_save, u, "big1", big, 9u * 1024u * 1024u) != 0 ||
        ((SaveWriteFn)PZ_SLOT(g_save, 0xc8))(g_save, u, "big2", big, 9u * 1024u * 1024u) != SAVE_TOO_BIG_HR ||
        ((SaveDeleteBlobFn)PZ_SLOT(g_save, 0xd0))(g_save, u, "big1") != 0 ||
        ((SaveWriteFn)PZ_SLOT(g_save, 0xc8))(g_save, u, "big2", big, 9u * 1024u * 1024u) != 0) {
        VirtualFree(big, 0u, MEM_RELEASE);
        return 0x3A6u;
    }
    VirtualFree(big, 0u, MEM_RELEASE);
    ((SaveCloseFn)PZ_SLOT(g_save, 0xc0))(g_save, u); /* closed without a submit */
    u = NULL;
    ((SaveCloseFn)PZ_SLOT(g_save, 0xc0))(g_save, NULL);

    /* A container named like a device is an ordinary container: its folder is not the device's name. */
    if (((SaveCreateContainerFn)PZ_SLOT(g_save, 0x80))(g_save, provider, "CON", &c2) != 0 ||
        ((SaveCreateUpdateFn)PZ_SLOT(g_save, 0xb8))(g_save, c2, NULL, &u) != 0 ||
        ((SaveWriteFn)PZ_SLOT(g_save, 0xc8))(g_save, u, "k", g_gs_a2, 10u) != 0 || GsSubmit(u) != 0) {
        return 0x3A7u;
    }
    ((SaveCloseFn)PZ_SLOT(g_save, 0xc0))(g_save, u);
    u = NULL;
    ((SaveCloseFn)PZ_SLOT(g_save, 0x88))(g_save, c2);
    step = GsVerifyFinal(provider);
    if (step != 0u) {
        return step;
    }

    /* Handles that were closed (or never were) are refused; the other configuration is its own folder. */
    ((SaveCloseFn)PZ_SLOT(g_save, 0x88))(g_save, c);
    ((SaveCloseFn)PZ_SLOT(g_save, 0x88))(g_save, c);
    g_nbrec = 0;
    if (((SaveBlobsFn)PZ_SLOT(g_save, 0x98))(g_save, c, NULL, NULL, &OnSaveBlob) != E_INVALIDARG_HR ||
        ((SaveCreateUpdateFn)PZ_SLOT(g_save, 0xb8))(g_save, c, NULL, &u) != E_INVALIDARG_HR || u != NULL || GsSubmit(u) != E_INVALIDARG_HR) {
        return 0x3A8u;
    }
    ((SaveCloseFn)PZ_SLOT(g_save, 0x30))(g_save, provider2);
    ((SaveCloseFn)PZ_SLOT(g_save, 0x30))(g_save, provider);
    if (GsQuota(provider, &q1) != E_INVALIDARG_HR || ((SaveEnumFn)PZ_SLOT(g_save, 0x70))(g_save, provider2, NULL, &OnSaveContainer) != E_INVALIDARG_HR) {
        return 0x3A9u;
    }
    return 0u;
}

#endif

static DWORD StepGameSave(void) {
    void* back = NULL;
    void* save_b = NULL;
    const void* provider = NULL;
    const void* c = NULL;
    long long q0 = -1;

    if (g_query(&kSaveProvider, &kSaveProvider, &g_save) != 0 || g_save == NULL ||
        g_query(&kSaveProvider, &kSaveIface2026, &save_b) != 0 || save_b != g_save) {
        return 0x380u;
    }
    if (((QueryInterfaceFn)PZ_SLOT(g_save, 0x00))(g_save, &kIidUnknown, &back) != 0 || back != g_save ||
        ((QueryInterfaceFn)PZ_SLOT(g_save, 0x00))(g_save, &kSaveIface2026, &back) != 0 || back != g_save ||
        ((QueryInterfaceFn)PZ_SLOT(g_save, 0x00))(g_save, &kIidOther, &back) != E_NOINTERFACE_HR || back != NULL) {
        return 0x381u;
    }

    /* The blocking forms (initialise 0x18, submit 0xd8) are not implemented: explicit failure, recorded. */
    if (((UnimplementedFn)PZ_SLOT(g_save, 0x18))(g_save) != E_NOTIMPL_HR || ((UnimplementedFn)PZ_SLOT(g_save, 0xd8))(g_save) != E_NOTIMPL_HR) {
        return 0x382u;
    }
    if (g_user_handle == NULL) {
        return 0x383u;
    }

#ifdef PZ_NO_STORAGE
    /* No data root (or one inside the package): there are no saves. Initialisation says so, and with no
     * provider nothing else has a handle to work with. */
    if (GsInit(g_user_handle, "any", &provider) != SAVE_NO_ACCESS_HR || provider != NULL) {
        return 0x384u;
    }
    if (GsQuota(NULL, &q0) != E_INVALIDARG_HR || GsDelete(NULL, "pz_probe/slot_1") != E_INVALIDARG_HR ||
        ((SaveCreateContainerFn)PZ_SLOT(g_save, 0x80))(g_save, NULL, "pz_probe/slot_1", &c) != E_INVALIDARG_HR || c != NULL) {
        return 0x385u;
    }
    return 0u;
#else
    (void)provider;
    (void)c;
    (void)q0;
    return GsStored();
#endif
}

/* ---- networking and display areas (ReVIctory xnetworking.rs, display.rs) ---------------------------------- */

static const GUID kNetProvider = {0x37e56907u, 0x2f10u, 0x41e8u, {0xb7u, 0x2fu, 0x36u, 0xedu, 0xb1u, 0x85u, 0x33u, 0x1au}};
static const GUID kNetIface2026 = {0xbf2346b2u, 0x39afu, 0x4658u, {0xb5u, 0xeau, 0x44u, 0x71u, 0x3cu, 0x7eu, 0x83u, 0xb3u}};
static const GUID kHdrProvider = {0x03f0fe74u, 0xfdd9u, 0x4e5cu, {0xb6u, 0x30u, 0xf9u, 0x33u, 0x9cu, 0x47u, 0xacu, 0xc5u}};
static const GUID kHdrIface = {0x35f07670u, 0x706eu, 0x4bfbu, {0x94u, 0x76u, 0x09u, 0x07u, 0x98u, 0xc5u, 0xebu, 0xf3u}};
static const GUID kShellId = {0x1b339674u, 0x328du, 0x4283u, {0xa2u, 0x00u, 0x31u, 0x71u, 0xf1u, 0x8du, 0x36u, 0x39u}};

#define NET_UNREACHABLE_HR ((PZ_HRESULT)0x800704CFL) /* HRESULT_FROM_WIN32(ERROR_NETWORK_UNREACHABLE) */

typedef struct ConnectivityHint {
    unsigned int level;
    unsigned int cost;
    unsigned int interface_type;
    unsigned char initialized;
    unsigned char approaching_data_limit;
    unsigned char over_data_limit;
    unsigned char roaming;
} ConnectivityHint;

typedef PZ_HRESULT(__stdcall* NetPortFn)(void* self, unsigned short* out);
typedef PZ_HRESULT(__stdcall* NetPortResultFn)(void* self, AsyncBlock* block, unsigned short* out);
typedef PZ_HRESULT(__stdcall* NetUrlFn)(void* self, const char* url, AsyncBlock* block);
typedef PZ_HRESULT(__stdcall* NetUrlWFn)(void* self, const WCHAR* url, AsyncBlock* block);
typedef PZ_HRESULT(__stdcall* NetSecResultFn)(void* self, AsyncBlock* block, SIZE_T size, SIZE_T* used, void* buffer, const void** info);
typedef PZ_HRESULT(__stdcall* NetVerifyFn)(void* self, void* request, const void* info);
typedef PZ_HRESULT(__stdcall* NetHintFn)(void* self, ConnectivityHint* out);
typedef unsigned int(__stdcall* HdrFn)(void* self, unsigned int preference, void* info);
typedef PZ_HRESULT(__stdcall* LaunchUriFn)(void* self, const void* user, const char* uri);
typedef PZ_HRESULT(__stdcall* AcquireDeferralFn)(void* self, void** out);
typedef void(__stdcall* CloseDeferralFn)(void* self, void* handle);

static AsyncBlock g_net_blocks[4];

static DWORD StepNetwork(void) {
    void* net = NULL;
    void* net_b = NULL;
    ConnectivityHint hint;
    unsigned short port = 0;
    unsigned long long tok = 0;
    unsigned long long tok2 = 0;
    SIZE_T size = 5u;
    SIZE_T used = 5u;
    char buffer[8];

    /* One object under both identifier pairs. */
    if (g_query(&kNetProvider, &kNetProvider, &net) != 0 || net == NULL || g_query(&kNetProvider, &kNetIface2026, &net_b) != 0 ||
        net_b != net) {
        return 0x3C0u;
    }

    /* Offline, truthfully: level None (1), cost unknown, initialized, nothing else set. */
    hint.level = 9u;
    hint.initialized = 0u;
    if (((NetHintFn)PZ_SLOT(net, 0x78))(net, &hint) != 0 || hint.level != 1u || hint.cost != 0u || hint.interface_type != 0u ||
        hint.initialized != 1u || hint.approaching_data_limit != 0u || hint.over_data_limit != 0u || hint.roaming != 0u ||
        ((NetHintFn)PZ_SLOT(net, 0x78))(net, NULL) != E_INVALIDARG_HR) {
        return 0x3C1u;
    }

    /* The preferred local UDP port: the documented default, blocking and as an async call. */
    if (((NetPortFn)PZ_SLOT(net, 0x18))(net, &port) != 0 || port != 3074u || ((NetPortFn)PZ_SLOT(net, 0x18))(net, NULL) != E_INVALIDARG_HR) {
        return 0x3C2u;
    }
    port = 0u;
    if (((UserBlockFn)PZ_SLOT(net, 0x20))(net, &g_net_blocks[0]) != 0 ||
        ((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_net_blocks[0], 0u) != 0 ||
        ((NetPortResultFn)PZ_SLOT(net, 0x28))(net, &g_net_blocks[0], &port) != 0 || port != 3074u) {
        return 0x3C3u;
    }

    /* Registrations (port changed 0x30 / 0x38, hint changed 0x80 / 0x88) hand out tokens and never fire. */
    if (((RegisterEventFn)PZ_SLOT(net, 0x30))(net, NULL, NULL, NULL, &tok) != 0 || tok == 0ull ||
        ((RegisterEventFn)PZ_SLOT(net, 0x80))(net, NULL, NULL, NULL, &tok2) != 0 || tok2 == 0ull || tok2 == tok ||
        ((RegisterEventFn)PZ_SLOT(net, 0x80))(net, NULL, NULL, NULL, NULL) != E_INVALIDARG_HR) {
        return 0x3C4u;
    }
    if (((UnregisterEventFn)PZ_SLOT(net, 0x38))(net, tok, 1u) != 1u || ((UnregisterEventFn)PZ_SLOT(net, 0x88))(net, tok2, 0u) != 1u ||
        ((UnregisterEventFn)PZ_SLOT(net, 0x88))(net, 0ull, 1u) != 0u) {
        return 0x3C5u;
    }

    /* Security information needs the Xbox network service: the call completes with the network error in both forms. */
    if (((NetUrlFn)PZ_SLOT(net, 0x40))(net, "https://example.invalid/", &g_net_blocks[1]) != 0 ||
        ((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_net_blocks[1], 0u) != NET_UNREACHABLE_HR ||
        ((GetResultSizeFn)PZ_SLOT(net, 0x48))(net, &g_net_blocks[1], &size) != NET_UNREACHABLE_HR ||
        ((NetSecResultFn)PZ_SLOT(net, 0x50))(net, &g_net_blocks[1], sizeof(buffer), &used, buffer, NULL) != NET_UNREACHABLE_HR) {
        return 0x3C6u;
    }
    if (((NetUrlWFn)PZ_SLOT(net, 0x58))(net, L"https://example.invalid/", &g_net_blocks[2]) != 0 ||
        ((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_net_blocks[2], 0u) != NET_UNREACHABLE_HR ||
        ((GetResultSizeFn)PZ_SLOT(net, 0x60))(net, &g_net_blocks[2], &size) != NET_UNREACHABLE_HR ||
        ((NetSecResultFn)PZ_SLOT(net, 0x68))(net, &g_net_blocks[2], sizeof(buffer), &used, buffer, NULL) != NET_UNREACHABLE_HR) {
        return 0x3C7u;
    }
    if (((NetVerifyFn)PZ_SLOT(net, 0x70))(net, NULL, NULL) != NET_UNREACHABLE_HR) {
        return 0x3C8u;
    }

    /* A slot beyond the known ones is an explicit failure. */
    if (((UnimplementedFn)PZ_SLOT(net, 0x90))(net) != E_NOTIMPL_HR) {
        return 0x3C9u;
    }
    return 0u;
}

static DWORD StepDisplay(void) {
    void* hdr = NULL;
    void* shell = NULL;
    void* d1 = NULL;
    void* d2 = NULL;
    unsigned int info[4];

    if (g_query(&kHdrProvider, &kHdrIface, &hdr) != 0 || hdr == NULL || g_query(&kShellId, &kShellId, &shell) != 0 || shell == NULL ||
        hdr == shell) {
        return 0x3E0u;
    }

    /* HDR: the console swap chain is SDR, so the answer is "disabled" (2) for either preference, and the
     * information record, defined for "enabled" only, is left alone. */
    info[0] = info[1] = info[2] = info[3] = 0xA5A5A5A5u;
    if (((HdrFn)PZ_SLOT(hdr, 0x20))(hdr, 0u, info) != 2u || ((HdrFn)PZ_SLOT(hdr, 0x20))(hdr, 1u, NULL) != 2u || info[0] != 0xA5A5A5A5u ||
        info[3] != 0xA5A5A5A5u) {
        return 0x3E1u;
    }
    if (((UnimplementedFn)PZ_SLOT(hdr, 0x18))(hdr) != E_NOTIMPL_HR) {
        return 0x3E2u;
    }

    /* Launching a URI: refused. */
    if (((LaunchUriFn)PZ_SLOT(shell, 0x18))(shell, NULL, "https://example.invalid/") != NOT_SUPPORTED_HR) {
        return 0x3E3u;
    }

    /* Screen timeout deferrals: two distinct handles; closing nothing is harmless; a handle that is no deferral is
     * recorded by the runtime and changes nothing. The runtime asks Windows to keep the display on while they are
     * held: the test watches the power requests - two held at once, then one after the first is closed (the
     * pauses give it time to look) - and the second is left held, for the runtime to release when this process ends. */
    if (((AcquireDeferralFn)PZ_SLOT(shell, 0x20))(shell, NULL) != E_INVALIDARG_HR) {
        return 0x3E4u;
    }
    if (((AcquireDeferralFn)PZ_SLOT(shell, 0x20))(shell, &d1) != 0 || d1 == NULL || ((AcquireDeferralFn)PZ_SLOT(shell, 0x20))(shell, &d2) != 0 ||
        d2 == NULL || d1 == d2) {
        return 0x3E5u;
    }
    Sleep(250u);
    ((CloseDeferralFn)PZ_SLOT(shell, 0x28))(shell, NULL);
    ((CloseDeferralFn)PZ_SLOT(shell, 0x28))(shell, d1);
    Sleep(250u);
    ((CloseDeferralFn)PZ_SLOT(shell, 0x28))(shell, d1); /* closed twice: not live any more, recorded, nothing else */
    return 0u;
}

/* ---- game UI and speech synthesis areas (ReVIctory xgameui.rs, speech.rs) ----------------------------------- */

static const GUID kUiProvider = {0xdfcd4649u, 0x4ff8u, 0x4043u, {0xbau, 0x07u, 0x35u, 0xd6u, 0x07u, 0xdfu, 0x98u, 0xb0u}};
static const GUID kUiIface2026 = {0xeaf669dfu, 0x5542u, 0x4590u, {0x99u, 0xa3u, 0x8du, 0xc0u, 0x61u, 0xf8u, 0x37u, 0xccu}};
static const GUID kSpeechProvider = {0x3e241977u, 0x6237u, 0x41e9u, {0x85u, 0x59u, 0x10u, 0x2cu, 0x2du, 0x99u, 0x83u, 0xf1u}};
static const GUID kSpeechIface = {0xd722b373u, 0x8c4du, 0x4692u, {0x9eu, 0x51u, 0xd6u, 0xadu, 0x9bu, 0x37u, 0xaau, 0x7du}};

typedef PZ_HRESULT(__stdcall* UiProfileFn)(void* self, AsyncBlock* block, const void* user, unsigned long long xuid);
typedef PZ_HRESULT(__stdcall* UiTextFn)(void* self, AsyncBlock* block, const char* title, const char* description, const char* default_text,
                                        unsigned int scope, unsigned int max_length);
typedef PZ_HRESULT(__stdcall* UiTextSizeFn)(void* self, AsyncBlock* block, unsigned int* out);
typedef PZ_HRESULT(__stdcall* UiTextResultFn)(void* self, AsyncBlock* block, unsigned int size, char* buffer, unsigned int* used);
typedef void(__stdcall* VoiceCallbackFn)(void* voice);
typedef PZ_HRESULT(__stdcall* SpeechVoicesFn)(void* self, void* context, VoiceCallbackFn callback);
typedef PZ_HRESULT(__stdcall* SpeechCreateFn)(void* self, const void** out);
typedef PZ_HRESULT(__stdcall* SpeechCloseFn)(void* self, const void* handle);
typedef PZ_HRESULT(__stdcall* SpeechVoiceFn)(void* self, const void* synthesizer, const void* voice);
typedef PZ_HRESULT(__stdcall* SpeechStreamFn)(void* self, const void* synthesizer, const char* words, const void** out);

typedef PZ_HRESULT(__stdcall* UiMessageFn)(void* self, AsyncBlock* block, const char* title, const char* content, const char* first,
                                           const char* second, const char* third, unsigned int default_button, unsigned int cancel_button);
typedef PZ_HRESULT(__stdcall* UiMessageResultFn)(void* self, AsyncBlock* block, unsigned int* out);
typedef PZ_HRESULT(__stdcall* UiErrorFn)(void* self, AsyncBlock* block, PZ_HRESULT code, const char* context);
typedef PZ_HRESULT(__stdcall* UiErrorResultFn)(void* self, AsyncBlock* block);

static AsyncBlock g_ui_blocks[3];
static AsyncBlock g_dialog_blocks[8];
static volatile LONG g_voice_calls;

static void __stdcall VoiceCallback(void* voice) {
    (void)voice;
    InterlockedIncrement(&g_voice_calls);
}

/* With a host (the test's): message and error dialogs end with what a person chose. The host's script:
 *   1. message, three buttons (default First, cancel Third): answered with the second shown button  -> Second (1)
 *   2. message, First and Third only (default Third, cancel First): answered with the second shown  -> Third (2)
 *   3. error dialog: answered with its only button                                                  -> S_OK
 *   4. message that nobody answers, then cancelled with XAsyncCancel                                -> E_ABORT
 *   5. message the host refuses to show                                                             -> E_FAIL
 *   6. message whose default button is not a shown one                                              -> E_INVALIDARG at once
 * Answers come from another thread after a delay, so the call is pending when it returns. */
static DWORD StepGameUiDialogs(void* ui) {
    unsigned int button = 0xA5A5A5A5u;
    PZ_HRESULT hr;

    if (((UiMessageFn)PZ_SLOT(ui, 0x18))(ui, &g_dialog_blocks[0], "Choose", "Pick one", "Yes", "No", "Later", 0u, 2u) != 0 ||
        ((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_dialog_blocks[0], 0u) != E_PENDING_HR) {
        return 0x406u;
    }
    if (((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_dialog_blocks[0], 1u) != 0 ||
        ((UiMessageResultFn)PZ_SLOT(ui, 0x20))(ui, &g_dialog_blocks[0], &button) != 0 || button != 1u) {
        return 0x407u;
    }
    button = 0xA5A5A5A5u;
    if (((UiMessageFn)PZ_SLOT(ui, 0x18))(ui, &g_dialog_blocks[1], "Two", "Second is empty", "First", NULL, "Third", 2u, 0u) != 0 ||
        ((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_dialog_blocks[1], 1u) != 0 ||
        ((UiMessageResultFn)PZ_SLOT(ui, 0x20))(ui, &g_dialog_blocks[1], &button) != 0 || button != 2u) {
        return 0x408u;
    }
    if (((UiErrorFn)PZ_SLOT(ui, 0x70))(ui, &g_dialog_blocks[2], (PZ_HRESULT)0x80070005L, "ctx") != 0 ||
        ((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_dialog_blocks[2], 1u) != 0 ||
        ((UiErrorResultFn)PZ_SLOT(ui, 0x78))(ui, &g_dialog_blocks[2]) != 0) {
        return 0x409u;
    }
    /* Nobody answers: it stays pending (the host answers nothing for it), and a cancel ends it with E_ABORT. */
    if (((UiMessageFn)PZ_SLOT(ui, 0x18))(ui, &g_dialog_blocks[3], "Hold", "Never answered", "OK", NULL, NULL, 0u, 0u) != 0) {
        return 0x40Au;
    }
    Sleep(150u);
    if (((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_dialog_blocks[3], 0u) != E_PENDING_HR) {
        return 0x40Bu;
    }
    ((CancelFn)PZ_SLOT(g_tq, 0x28))(g_tq, &g_dialog_blocks[3]);
    if (((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_dialog_blocks[3], 1u) != E_ABORT_HR) {
        return 0x40Cu;
    }
    /* The host refuses: the call fails, it is not answered for anyone. */
    if (((UiMessageFn)PZ_SLOT(ui, 0x18))(ui, &g_dialog_blocks[4], "Refused", "No room", "OK", NULL, NULL, 0u, 0u) != 0 ||
        ((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_dialog_blocks[4], 1u) != E_FAIL_HR) {
        return 0x40Du;
    }
    /* A default button that is not shown, and no button at all, are invalid arguments. */
    hr = ((UiMessageFn)PZ_SLOT(ui, 0x18))(ui, &g_dialog_blocks[5], "Bad", "x", "OK", NULL, NULL, 1u, 0u);
    if (hr != E_INVALIDARG_HR ||
        ((UiMessageFn)PZ_SLOT(ui, 0x18))(ui, &g_dialog_blocks[5], "Bad", "x", NULL, "", NULL, 0u, 0u) != E_INVALIDARG_HR ||
        ((UiMessageFn)PZ_SLOT(ui, 0x18))(ui, NULL, "Bad", "x", "OK", NULL, NULL, 0u, 0u) != E_INVALIDARG_HR ||
        ((UiMessageResultFn)PZ_SLOT(ui, 0x20))(ui, &g_dialog_blocks[0], NULL) != E_INVALIDARG_HR) {
        return 0x40Eu;
    }
    /* "leave": a dialog nobody answered stays open when the guest ends; the runtime withdraws it at the host. */
    if (CommandLineHas(L"leave") &&
        ((UiMessageFn)PZ_SLOT(ui, 0x18))(ui, &g_dialog_blocks[6], "Left", "Open at exit", "OK", NULL, NULL, 0u, 0u) != 0) {
        return 0x40Fu;
    }
    return 0u;
}

/* Command-line word "undrawable": the test's host takes each dialog and then reports that it cannot draw it.
 *   1. message dialog: the call ends with E_FAIL (never with a button), the result slot says the same
 *   2. error dialog: E_FAIL
 *   3. a third message dialog, which the host does answer (button First): the service works after a failure */
static DWORD StepGameUiUndrawable(void* ui) {
    unsigned int button = 0xA5A5A5A5u;

    if (((UiMessageFn)PZ_SLOT(ui, 0x18))(ui, &g_dialog_blocks[0], "Unseen", "Cannot be drawn", "OK", "Cancel", NULL, 0u, 1u) != 0 ||
        ((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_dialog_blocks[0], 1u) != E_FAIL_HR) {
        return 0x430u;
    }
    if (((UiMessageResultFn)PZ_SLOT(ui, 0x20))(ui, &g_dialog_blocks[0], &button) != E_FAIL_HR || button != 0xA5A5A5A5u) {
        return 0x431u; /* no button was chosen: none is reported */
    }
    if (((UiErrorFn)PZ_SLOT(ui, 0x70))(ui, &g_dialog_blocks[1], (PZ_HRESULT)0x80070005L, "ctx") != 0 ||
        ((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_dialog_blocks[1], 1u) != E_FAIL_HR) {
        return 0x432u;
    }
    if (((UiMessageFn)PZ_SLOT(ui, 0x18))(ui, &g_dialog_blocks[2], "Seen", "Answered", "OK", NULL, NULL, 0u, 0u) != 0 ||
        ((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_dialog_blocks[2], 1u) != 0 ||
        ((UiMessageResultFn)PZ_SLOT(ui, 0x20))(ui, &g_dialog_blocks[2], &button) != 0 || button != 0u) {
        return 0x433u;
    }
    return 0u;
}

static DWORD StepGameUi(void) {
    void* ui = NULL;
    void* ui_b = NULL;
    void* back = NULL;
    unsigned int size = 0xA5A5A5A5u;
    unsigned int used = 0xA5A5A5A5u;
    char buffer[8];

    /* One object under one identifier pair: not under the provider as interface. */
    if (g_query(&kUiProvider, &kUiIface2026, &ui) != 0 || ui == NULL || g_query(&kUiProvider, &kUiIface2026, &ui_b) != 0 || ui_b != ui ||
        g_query(&kUiProvider, &kUiProvider, &back) != NOT_SUPPORTED_HR || back != NULL) {
        return 0x400u;
    }
    if (((QueryInterfaceFn)PZ_SLOT(ui, 0x00))(ui, &kUiIface2026, &back) != 0 || back != ui ||
        ((QueryInterfaceFn)PZ_SLOT(ui, 0x00))(ui, &kSpeechIface, &back) != E_NOINTERFACE_HR) {
        return 0x401u;
    }

    /* A profile card has nothing a person decides: it is closed at once (and the runtime records that nothing was shown). */
    if (((UiProfileFn)PZ_SLOT(ui, 0x38))(ui, &g_ui_blocks[0], NULL, 1ull) != 0 ||
        ((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_ui_blocks[0], 0u) != 0 || ((UserBlockFn)PZ_SLOT(ui, 0x40))(ui, &g_ui_blocks[0]) != 0) {
        return 0x402u;
    }

    /* Text entry: nobody can type, so the call is cancelled (E_ABORT) at every step and nothing is written. */
    for (size = 0u; size < 8u; ++size) {
        buffer[size] = 'X';
    }
    size = 0xA5A5A5A5u;
    if (((UiTextFn)PZ_SLOT(ui, 0x88))(ui, &g_ui_blocks[1], "Name", "Type a name", "abc", 0u, 16u) != 0 ||
        ((GetStatusFn)PZ_SLOT(g_tq, 0x18))(g_tq, &g_ui_blocks[1], 0u) != E_ABORT_HR) {
        return 0x403u;
    }
    if (((UiTextSizeFn)PZ_SLOT(ui, 0x90))(ui, &g_ui_blocks[1], &size) != E_ABORT_HR || size != 0xA5A5A5A5u ||
        ((UiTextResultFn)PZ_SLOT(ui, 0x98))(ui, &g_ui_blocks[1], sizeof(buffer), buffer, &used) != E_ABORT_HR || used != 0xA5A5A5A5u ||
        buffer[0] != 'X' || buffer[7] != 'X') {
        return 0x404u;
    }

    if (CommandLineHas(L"dialogs")) {
        /* A host shows the message and error dialogs: they end with what a person chose. */
        const DWORD dialogs = StepGameUiDialogs(ui);
        if (dialogs != 0u) {
            return dialogs;
        }
    } else if (CommandLineHas(L"undrawable")) {
        const DWORD undrawable = StepGameUiUndrawable(ui);
        if (undrawable != 0u) {
            return undrawable;
        }
    } else if (((UnimplementedFn)PZ_SLOT(ui, 0x18))(ui) != E_NOTIMPL_HR || ((UnimplementedFn)PZ_SLOT(ui, 0x20))(ui) != E_NOTIMPL_HR ||
               ((UnimplementedFn)PZ_SLOT(ui, 0x70))(ui) != E_NOTIMPL_HR || ((UnimplementedFn)PZ_SLOT(ui, 0x78))(ui) != E_NOTIMPL_HR) {
        /* Without a host nobody can answer a dialog: not implemented, never answered for a person. */
        return 0x405u;
    }
    /* The player picker ends with the choice of a person: not implemented. */
    if (((UnimplementedFn)PZ_SLOT(ui, 0x58))(ui) != E_NOTIMPL_HR) {
        return 0x405u;
    }
    return 0u;
}

static DWORD StepSpeech(void) {
    void* speech = NULL;
    void* back = NULL;
    const void* synth = NULL;
    const void* stream = (const void*)(ULONG_PTR)0x1234u;

    if (g_query(&kSpeechProvider, &kSpeechIface, &speech) != 0 || speech == NULL || g_query(&kSpeechProvider, &kSpeechProvider, &back) != NOT_SUPPORTED_HR ||
        back != NULL) {
        return 0x420u;
    }
    if (((QueryInterfaceFn)PZ_SLOT(speech, 0x00))(speech, &kSpeechIface, &back) != 0 || back != speech ||
        ((QueryInterfaceFn)PZ_SLOT(speech, 0x00))(speech, &kUiIface2026, &back) != E_NOINTERFACE_HR) {
        return 0x421u;
    }

    /* No voice is installed: enumeration succeeds and its callback never runs. */
    if (((SpeechVoicesFn)PZ_SLOT(speech, 0x40))(speech, NULL, VoiceCallback) != 0 || g_voice_calls != 0) {
        return 0x422u;
    }

    /* A synthesizer with no voices can be created and closed; any other handle is refused. */
    if (((SpeechCreateFn)PZ_SLOT(speech, 0x48))(speech, NULL) != E_INVALIDARG_HR || ((SpeechCreateFn)PZ_SLOT(speech, 0x48))(speech, &synth) != 0 ||
        synth == NULL || ((SpeechCloseFn)PZ_SLOT(speech, 0x50))(speech, synth) != 0 ||
        ((SpeechCloseFn)PZ_SLOT(speech, 0x50))(speech, NULL) != E_INVALIDARG_HR) {
        return 0x423u;
    }

    /* No voice can be selected, and no audio is produced: no stream is made, and none of the empty kind either. */
    if (((SpeechVoiceFn)PZ_SLOT(speech, 0x58))(speech, synth, NULL) != E_NOTIMPL_HR ||
        ((SpeechVoiceFn)PZ_SLOT(speech, 0x60))(speech, synth, "voice") != E_NOTIMPL_HR) {
        return 0x424u;
    }
    if (((SpeechStreamFn)PZ_SLOT(speech, 0x68))(speech, synth, "Hello", &stream) != E_NOTIMPL_HR || stream != NULL) {
        return 0x425u;
    }
    stream = (const void*)(ULONG_PTR)0x1234u;
    if (((SpeechStreamFn)PZ_SLOT(speech, 0xa8))(speech, synth, "<speak>Hello</speak>", &stream) != E_NOTIMPL_HR || stream != NULL) {
        return 0x426u;
    }

    /* The closed caption slot of the same object is not implemented. */
    if (((UnimplementedFn)PZ_SLOT(speech, 0x18))(speech) != E_NOTIMPL_HR) {
        return 0x427u;
    }
    return 0u;
}

DWORD __stdcall ConsoleServicesEntry(void) {
    HMODULE runtime;
    InitializeApiImplEx2Fn initialize;
    UninitializeApiImplFn uninitialize;
    DWORD step;

    if (XGameRuntimeInitialize() != 0) {
        return 0x201u;
    }
    runtime = LoadLibraryExA("xgameruntime.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (runtime == NULL) {
        return 0x202u;
    }
    initialize = (InitializeApiImplEx2Fn)GetProcAddress(runtime, "InitializeApiImplEx2");
    g_query = (QueryApiImplFn)GetProcAddress(runtime, "QueryApiImpl");
    uninitialize = (UninitializeApiImplFn)GetProcAddress(runtime, "UninitializeApiImpl");
    if (initialize == NULL || g_query == NULL || uninitialize == NULL) {
        return 0x203u;
    }
    if (initialize(1ull, 2ull, 0ull, NULL) != 0) {
        return 0x204u;
    }
    if (g_query(&kTaskQueue, &kTaskQueue, &g_tq) != 0 || g_tq == NULL) {
        return 0x205u;
    }
    if (((RefFn)PZ_SLOT(g_tq, 0x10))(g_tq) != 0ul || ((RefFn)PZ_SLOT(g_tq, 0x08))(g_tq) != 1ul) {
        return 0x206u; /* one reference per query: released to zero, one taken back */
    }

    step = StepObjectAndManual();
    if (step == 0u) {
        step = StepImmediateAndModes();
    }
    if (step == 0u) {
        step = StepAsync();
    }
    if (step == 0u) {
        step = StepThreadPool();
    }
    if (step == 0u) {
        step = StepSerialized();
    }
    if (step == 0u) {
        step = StepProcessQueue();
    }
    if (step == 0u) {
        step = StepSystem();
    }
    if (step == 0u) {
        step = StepUser();
    }
    if (step == 0u) {
        step = StepGame();
    }
    if (step == 0u) {
        step = StepStorage();
    }
    if (step == 0u) {
        step = StepPackage();
    }
    if (step == 0u) {
        step = StepGameSave();
    }
    if (step == 0u) {
        step = StepNetwork();
    }
    if (step == 0u) {
        step = StepDisplay();
    }
    if (step == 0u) {
        step = StepGameUi();
    }
    if (step == 0u) {
        step = StepSpeech();
    }
    ((RefFn)PZ_SLOT(g_tq, 0x10))(g_tq);
    uninitialize();
    XGameRuntimeUninitialize();
    return step != 0u ? step : 0x7001u;
}
