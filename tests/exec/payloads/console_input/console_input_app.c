// SPDX-License-Identifier: GPL-3.0-or-later
/* ADR-064 console input probe guest: a stand-in for a console title's input code, written for
 * Project Zero.
 *
 * It imports gameinput.dll!GameInputCreate by ordinal 1 (as a title does), gets the input interface,
 * polls the current gamepad reading and reads the reading, the device and the gamepad state through the
 * function tables at the start of each object, by table offset (slot layout as ReVIctory reads it:
 * crates/victory-hle/src/modules/gameinput.rs; GPL-3.0-or-later). Loaded by Windows itself this program
 * fails with "module not found".
 *
 * The test (tests/console/console_input_tests.cpp) scripts the host controllers by ROUND: the fake source
 * counts the polls of slot 0, and every call below that polls (current reading with no device or with
 * device 0, device status of device 0) is one round. The script, expected here as the exact state the
 * title must read (S1..S3 are listed with their host values in the test):
 *   round 1 slot 0 not connected          round 6  slot 0 S2, slot 2 S3
 *   round 2..4 slot 0 S1                  round 7  slot 0 S2, slot 2 S3
 *   round 5 slot 0 S2                     round 8+ slot 0 not connected, slot 2 S3
 *
 * Freestanding (no C runtime, zero Project Zero headers). The exit code tells how far it got:
 *   0x7001  every step passed (console_input_app)      0x7002  every step passed (console_input_none_app)
 *   0x4xx   the step that failed (see the returns below)
 */
#include <windows.h>

typedef long PZ_HRESULT;

#define E_NOTIMPL_HR ((PZ_HRESULT)0x80004001L)
#define E_NOINTERFACE_HR ((PZ_HRESULT)0x80004002L)
#define E_INVALIDARG_HR ((PZ_HRESULT)0x80070057L)
#define DEVICE_DISCONNECTED_HR ((PZ_HRESULT)0x838A0001L)
#define READING_NOT_FOUND_HR ((PZ_HRESULT)0x838A0003L)

#define KIND_GAMEPAD 0x00040000u
#define KIND_KEYBOARD 0x00000010u

__declspec(dllimport) PZ_HRESULT __stdcall GameInputCreate(void** out);

#define PZ_SLOT(object, offset) ((*(void* const* const*)(object))[(offset) / 8u])

typedef PZ_HRESULT(__stdcall* QueryFn)(void* self, const GUID* iid, void** out);
typedef unsigned long(__stdcall* RefFn)(void* self);
typedef unsigned long long(__stdcall* TimestampFn)(void* self);
typedef PZ_HRESULT(__stdcall* CurrentFn)(void* self, unsigned int kind, void* device, void** out);
typedef PZ_HRESULT(__stdcall* UnimplementedFn)(void* self);
typedef unsigned char(__stdcall* FlagFn)(void* self);
typedef unsigned int(__stdcall* CountFn)(void* self);
typedef const unsigned char*(__stdcall* InfoFn)(void* self);
typedef unsigned int(__stdcall* StatusFn)(void* self);
typedef unsigned int(__stdcall* KindFn)(void* self);
typedef unsigned long long(__stdcall* SequenceFn)(void* self, unsigned int kind);
typedef void(__stdcall* DeviceFn)(void* self, void** out);
typedef unsigned char(__stdcall* PadStateFn)(void* self, unsigned int* out);

static const GUID kIidUnknown = {0x00000000u, 0x0000u, 0x0000u, {0xc0u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x46u}};

static void* g_in;

static PZ_HRESULT Current(unsigned int kind, void* device, void** out) {
    return ((CurrentFn)PZ_SLOT(g_in, 0x20))(g_in, kind, device, out);
}

static DWORD StepInterface(void) {
    void* again = NULL;
    GUID unused = kIidUnknown;
    void* out = (void*)1;

    if (GameInputCreate(&g_in) != 0 || g_in == NULL) {
        return 0x401u;
    }
    if (GameInputCreate(&again) != 0 || again != g_in) {
        return 0x402u; /* one object, a reference per call */
    }
    if (((RefFn)PZ_SLOT(g_in, 0x10))(g_in) != 1ul) {
        return 0x403u;
    }
    if (((RefFn)PZ_SLOT(g_in, 0x08))(g_in) != 2ul) {
        return 0x404u;
    }
    if (((RefFn)PZ_SLOT(g_in, 0x10))(g_in) != 1ul || ((RefFn)PZ_SLOT(g_in, 0x10))(g_in) != 0ul) {
        return 0x405u;
    }
    if (((RefFn)PZ_SLOT(g_in, 0x08))(g_in) != 1ul) {
        return 0x406u; /* the object outlives its last reference: it is the process's */
    }
    if (GameInputCreate(NULL) != E_INVALIDARG_HR) {
        return 0x407u;
    }
    /* No other interface is offered. */
    if (((QueryFn)PZ_SLOT(g_in, 0x00))(g_in, &unused, &out) != E_NOINTERFACE_HR || out != NULL) {
        return 0x408u;
    }
    return 0u;
}

#ifdef PZ_NO_PAD

/* No controller is ever connected: no reading, never a neutral pad. */
static DWORD StepNoController(void) {
    void* out = (void*)1;
    void* bogus_device = (void*)8;

    if (Current(KIND_GAMEPAD, NULL, &out) != READING_NOT_FOUND_HR || out != NULL) {
        return 0x410u;
    }
    out = (void*)1;
    if (Current(KIND_GAMEPAD, NULL, &out) != READING_NOT_FOUND_HR || out != NULL) {
        return 0x411u; /* and again: still none */
    }
    out = (void*)1;
    if (Current(KIND_KEYBOARD, NULL, &out) != READING_NOT_FOUND_HR || out != NULL) {
        return 0x412u;
    }
    if (Current(KIND_GAMEPAD, NULL, NULL) != E_INVALIDARG_HR) {
        return 0x413u;
    }
    out = (void*)1;
    if (Current(KIND_GAMEPAD, bogus_device, &out) != E_INVALIDARG_HR || out != NULL) {
        return 0x414u; /* a device that is not the interface's */
    }
    return 0u;
}

DWORD __stdcall ConsoleInputEntry(void) {
    DWORD step = StepInterface();
    if (step == 0u) {
        step = StepNoController();
    }
    if (step != 0u) {
        return step;
    }
    return ((RefFn)PZ_SLOT(g_in, 0x10))(g_in) == 0ul ? 0x7002u : 0x4FFu;
}

#elif defined(PZ_KEYS)

/* The host keyboard, scripted by the test one round per call that polls (every call below with no device
 * or with the keyboard's device). Rounds: 1 no key, 2 and 3 Enter + A, 4 on Escape. */
typedef struct KeyRecord {
    unsigned int scan_code;
    unsigned int code_point;
    unsigned char virtual_key;
    unsigned char dead_key;
} KeyRecord;

typedef unsigned int(__stdcall* KeyStateFn)(void* self, unsigned int count, KeyRecord* out);

static void* DeviceOf(void* reading) {
    void* device = NULL;
    ((DeviceFn)PZ_SLOT(reading, 0x30))(reading, &device);
    return device;
}

static unsigned int KeyCount(void* reading) {
    return ((CountFn)PZ_SLOT(reading, 0x70))(reading);
}

static DWORD StepKeyboard(void) {
    void* r1 = NULL;
    void* r2 = NULL;
    void* r3 = NULL;
    void* r4 = NULL;
    void* r5 = NULL;
    void* out = (void*)1;
    void* dev;
    const unsigned char* info;
    KeyRecord keys[4];
    unsigned int i;
    unsigned int pad_state[7];

    /* round 1: a keyboard with no key held is connected: an empty reading */
    if (Current(KIND_KEYBOARD, NULL, &r1) != 0 || r1 == NULL) {
        return 0x440u;
    }
    if (((KindFn)PZ_SLOT(r1, 0x18))(r1) != KIND_KEYBOARD) {
        return 0x441u;
    }
    if (((SequenceFn)PZ_SLOT(r1, 0x20))(r1, KIND_KEYBOARD) != 1ull || ((SequenceFn)PZ_SLOT(r1, 0x20))(r1, KIND_GAMEPAD) != 0ull) {
        return 0x442u;
    }
    if (KeyCount(r1) != 0u || ((KeyStateFn)PZ_SLOT(r1, 0x78))(r1, 4u, keys) != 0u) {
        return 0x443u;
    }
    pad_state[0] = 0xDEADBEEFu;
    if (((PadStateFn)PZ_SLOT(r1, 0xb0))(r1, pad_state) != 0 || pad_state[0] != 0xDEADBEEFu) {
        return 0x444u; /* a keyboard reading has no gamepad state */
    }

    /* round 2: Enter and A: a new reading, keys in virtual-key order */
    if (Current(KIND_KEYBOARD, NULL, &r2) != 0 || r2 == NULL || r2 == r1) {
        return 0x445u;
    }
    if (((SequenceFn)PZ_SLOT(r2, 0x20))(r2, KIND_KEYBOARD) != 2ull || KeyCount(r2) != 2u) {
        return 0x446u;
    }
    for (i = 0; i < 4u; ++i) {
        keys[i].scan_code = 0xDEADBEEFu;
        keys[i].code_point = 0xDEADBEEFu;
        keys[i].virtual_key = 0xEEu;
        keys[i].dead_key = 0xEEu;
    }
    if (((KeyStateFn)PZ_SLOT(r2, 0x78))(r2, 1u, keys) != 1u || keys[0].virtual_key != 0x0Du || keys[0].scan_code != 0x1Cu ||
        keys[0].code_point != 0u || keys[0].dead_key != 0u || keys[1].virtual_key != 0xEEu) {
        return 0x447u; /* room for one: one key, nothing written past it */
    }
    if (((KeyStateFn)PZ_SLOT(r2, 0x78))(r2, 4u, keys) != 2u || keys[1].virtual_key != 0x41u || keys[1].scan_code == 0u ||
        keys[2].virtual_key != 0xEEu) {
        return 0x448u;
    }
    if (((KeyStateFn)PZ_SLOT(r2, 0x78))(r2, 4u, NULL) != 0u) {
        return 0x449u;
    }

    /* round 3: the same keys: the same reading */
    if (Current(KIND_KEYBOARD, NULL, &r3) != 0 || r3 != r2) {
        return 0x44Au;
    }
    if (((RefFn)PZ_SLOT(r3, 0x10))(r3) != 1ul) {
        return 0x44Bu;
    }

    /* round 4: Escape alone: a new reading; the one held still has its two keys */
    if (Current(KIND_KEYBOARD, NULL, &r4) != 0 || r4 == NULL || r4 == r2) {
        return 0x44Cu;
    }
    if (((SequenceFn)PZ_SLOT(r4, 0x20))(r4, KIND_KEYBOARD) != 3ull || KeyCount(r4) != 1u || KeyCount(r2) != 2u) {
        return 0x44Du;
    }
    if (((KeyStateFn)PZ_SLOT(r4, 0x78))(r4, 4u, keys) != 1u || keys[0].virtual_key != 0x1Bu || keys[0].scan_code != 1u) {
        return 0x44Eu;
    }
    /* round 5: a mask with both kinds still finds the keyboard (no pad is connected) */
    if (Current(KIND_GAMEPAD | KIND_KEYBOARD, NULL, &r5) != 0 || r5 != r4) {
        return 0x44Fu;
    }
    /* round 6: no gamepad is connected */
    out = (void*)1;
    if (Current(KIND_GAMEPAD, NULL, &out) != READING_NOT_FOUND_HR || out != NULL) {
        return 0x450u;
    }

    /* the device: round 7 (its status), id, supported input and no motors */
    dev = DeviceOf(r4);
    if (dev == NULL || DeviceOf(r2) != dev) {
        return 0x451u;
    }
    if (((StatusFn)PZ_SLOT(dev, 0x20))(dev) != 3u) {
        return 0x452u;
    }
    info = ((InfoFn)PZ_SLOT(dev, 0x18))(dev);
    if (info == NULL || info[0x20 + 31] != 5u || *(const unsigned int*)(info + 0x68) != KIND_KEYBOARD ||
        *(const unsigned int*)(info + 0x6c) != 0u) {
        return 0x453u;
    }
    /* round 8: asking for the keyboard by its device */
    out = NULL;
    if (Current(KIND_KEYBOARD, dev, &out) != 0 || out != r4) {
        return 0x454u;
    }
    /* round 9: the gamepad kind asked of the keyboard's device: nothing of that kind */
    out = (void*)1;
    if (Current(KIND_GAMEPAD, dev, &out) != READING_NOT_FOUND_HR || out != NULL) {
        return 0x455u;
    }
    /* the mouse is not served (as in ReVIctory): no reading of its kind, its state slot is a recorded gap */
    out = (void*)1;
    if (Current(0x20u, NULL, &out) != READING_NOT_FOUND_HR || out != NULL) {
        return 0x456u; /* round 10 */
    }
    if (((FlagFn)PZ_SLOT(r4, 0x80))(r4) != 0) {
        return 0x457u;
    }
    /* r4 was handed three times (rounds 4, 5 and 8) */
    if (((RefFn)PZ_SLOT(r4, 0x10))(r4) != 2ul || ((RefFn)PZ_SLOT(r4, 0x10))(r4) != 1ul || ((RefFn)PZ_SLOT(r4, 0x10))(r4) != 0ul) {
        return 0x458u;
    }
    return 0u;
}

DWORD __stdcall ConsoleInputEntry(void) {
    DWORD step = StepInterface();
    if (step == 0u) {
        step = StepKeyboard();
    }
    if (step != 0u) {
        return step;
    }
    return ((RefFn)PZ_SLOT(g_in, 0x10))(g_in) == 0ul ? 0x7003u : 0x4FFu;
}

#elif defined(PZ_RUMBLE)

/* Rumble: the device of a connected pad (slot 0) is told to vibrate through its slot 0x50 with the four levels
 * of GameInputRumbleParams (low, high, left trigger, right trigger; floats). The test's fake source records
 * what reaches the host. The program ends with the last effect still running. */
typedef void(__stdcall* RumbleFn)(void* self, const unsigned int* params);

/* The levels as float bit patterns (no C runtime here, so no float arithmetic). */
#define F_0 0x00000000u
#define F_0_25 0x3E800000u
#define F_0_3 0x3E99999Au
#define F_0_5 0x3F000000u
#define F_0_75 0x3F400000u
#define F_1 0x3F800000u
#define F_2 0x40000000u
#define F_MINUS_1 0xBF800000u
#define F_NAN 0x7FC00000u

static void Rumble(void* device, unsigned int low, unsigned int high, unsigned int left_trigger, unsigned int right_trigger) {
    unsigned int params[4];
    params[0] = low;
    params[1] = high;
    params[2] = left_trigger;
    params[3] = right_trigger;
    ((RumbleFn)PZ_SLOT(device, 0x50))(device, params);
}

static DWORD StepRumble(void) {
    void* r = NULL;
    void* dev = NULL;
    const unsigned char* info;

    if (Current(KIND_GAMEPAD, NULL, &r) != 0 || r == NULL) {
        return 0x460u;
    }
    ((DeviceFn)PZ_SLOT(r, 0x30))(r, &dev);
    info = dev != NULL ? ((InfoFn)PZ_SLOT(dev, 0x18))(dev) : NULL;
    if (info == NULL || *(const unsigned int*)(info + 0x6c) != 3u) {
        return 0x461u; /* a pad has the low and the high frequency motor */
    }
    Rumble(dev, F_0_5, F_1, F_0, F_0);          /* host: 32767, 65535 */
    Rumble(dev, F_0_25, F_0, F_0, F_0);         /* host: 16383, 0 (replaces the first) */
    Rumble(dev, F_0, F_0, F_0_3, F_0);          /* host: 0, 0; the trigger motor is a recorded gap */
    Rumble(dev, F_2, F_MINUS_1, F_0, F_0);      /* clamped: 65535, 0 */
    Rumble(dev, F_NAN, F_0, F_0, F_0);          /* not a level: 0, 0 */
    Rumble(dev, F_0, F_0_75, F_0, F_0);         /* host: 0, 49151 */
    Rumble(dev, F_0, F_0, F_0, F_0);            /* a plain stop: 0, 0 */
    ((RumbleFn)PZ_SLOT(dev, 0x50))(dev, NULL);  /* no parameters: 0, 0 */
    Rumble(dev, F_1, F_0_5, F_0, F_0);          /* host: 65535, 32767 - running at the end */
    if (((RefFn)PZ_SLOT(r, 0x10))(r) != 0ul) {
        return 0x462u;
    }
    return 0u;
}

DWORD __stdcall ConsoleInputEntry(void) {
    DWORD step = StepInterface();
    if (step == 0u) {
        step = StepRumble();
    }
    if (step != 0u) {
        return step;
    }
    return ((RefFn)PZ_SLOT(g_in, 0x10))(g_in) == 0ul ? 0x7004u : 0x4FFu;
}

#else

/* The gamepad state as the title reads it: buttons, then six floats, kept as their bit patterns. */
typedef struct Pad {
    unsigned int buttons, left_trigger, right_trigger, left_x, left_y, right_x, right_y;
} Pad;

/* Menu|A|B|Up|LeftShoulder|LeftStick; trigger 128/255 and 255/255; sticks 16383/32767, -16384/32767, 0, 32767/32767 */
static const Pad kS1 = {0x144Du, 0x3F008081u, 0x3F800000u, 0x3EFFFE00u, 0xBF000100u, 0x00000000u, 0x3F800000u};
/* View|X|Y|Down|Left|Right|RightShoulder|RightStick; triggers 0 and 1/255; sticks -1 (from -32768), 1, -1000/32767, 1000/32767 */
static const Pad kS2 = {0x2BB2u, 0x00000000u, 0x3B808081u, 0xBF800000u, 0x3F800000u, 0xBCFA01F4u, 0x3CFA01F4u};
/* a connected pad at rest, left trigger 7/255 */
static const Pad kS3 = {0x0000u, 0x3CE0E0E1u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u};

static int SamePad(const unsigned int* got, const Pad* want) {
    return got[0] == want->buttons && got[1] == want->left_trigger && got[2] == want->right_trigger &&
           got[3] == want->left_x && got[4] == want->left_y && got[5] == want->right_x && got[6] == want->right_y;
}

/* The reading's gamepad state (slot 0xb0) equals `want`. */
static int ReadingIs(void* reading, const Pad* want) {
    unsigned int state[7];
    unsigned int i;
    for (i = 0; i < 7u; ++i) {
        state[i] = 0xDEADBEEFu;
    }
    if (((PadStateFn)PZ_SLOT(reading, 0xb0))(reading, state) == 0) {
        return 0;
    }
    return SamePad(state, want);
}

static void* DeviceOf(void* reading) {
    void* device = NULL;
    ((DeviceFn)PZ_SLOT(reading, 0x30))(reading, &device);
    return device;
}

/* The id the provider gives host controller slot `slot`: "projectzero" and the slot + 1 in the last byte. */
static int DeviceIdIs(void* device, unsigned int slot) {
    const unsigned char* info = ((InfoFn)PZ_SLOT(device, 0x18))(device);
    static const char name[] = "projectzero";
    unsigned int i;
    if (info == NULL || *(const unsigned int*)info != 0x140u) {
        return 0;
    }
    for (i = 0; i < 11u; ++i) {
        if (info[0x20 + i] != (unsigned char)name[i]) {
            return 0;
        }
    }
    return info[0x20 + 31] == (unsigned char)(slot + 1u);
}

static DWORD StepReadings(void) {
    void* out;
    void* r2;
    void* r4;
    void* r5;
    void* r6;
    void* dev0;
    void* dev2;
    unsigned long long t2;

    /* round 1: slot 0 not connected, nothing else either */
    out = (void*)1;
    if (Current(KIND_GAMEPAD, NULL, &out) != READING_NOT_FOUND_HR || out != NULL) {
        return 0x410u;
    }
    if (Current(KIND_GAMEPAD, NULL, NULL) != E_INVALIDARG_HR) {
        return 0x411u; /* no place for the reading: refused without polling (no round) */
    }

    /* round 2: slot 0 S1 */
    r2 = NULL;
    if (Current(KIND_GAMEPAD, NULL, &r2) != 0 || r2 == NULL) {
        return 0x412u;
    }
    if (((KindFn)PZ_SLOT(r2, 0x18))(r2) != KIND_GAMEPAD) {
        return 0x413u;
    }
    if (((SequenceFn)PZ_SLOT(r2, 0x20))(r2, KIND_GAMEPAD) != 1ull || ((SequenceFn)PZ_SLOT(r2, 0x20))(r2, KIND_KEYBOARD) != 0ull) {
        return 0x414u; /* the first reading of its device; a kind it does not have has no sequence */
    }
    t2 = ((TimestampFn)PZ_SLOT(r2, 0x28))(r2);
    if (((TimestampFn)PZ_SLOT(g_in, 0x18))(g_in) < t2) {
        return 0x415u;
    }
    if (!ReadingIs(r2, &kS1)) {
        return 0x416u;
    }
    dev0 = DeviceOf(r2);
    if (dev0 == NULL || !DeviceIdIs(dev0, 0u)) {
        return 0x417u;
    }
    /* round 3: slot 0 S1 */
    if (((StatusFn)PZ_SLOT(dev0, 0x20))(dev0) != 3u) {
        return 0x418u; /* connected, input enabled */
    }

    /* round 4: slot 0 S1 again: the same reading, not a new one */
    out = NULL;
    if (Current(KIND_GAMEPAD, NULL, &out) != 0 || out != r2) {
        return 0x419u;
    }
    if (((RefFn)PZ_SLOT(r2, 0x10))(r2) != 1ul) {
        return 0x41Au; /* two references held (the same reading twice), one given back */
    }

    /* round 5: slot 0 S2: a new reading; the one the title still holds does not change */
    r5 = NULL;
    if (Current(KIND_GAMEPAD, NULL, &r5) != 0 || r5 == NULL || r5 == r2) {
        return 0x41Bu;
    }
    if (((SequenceFn)PZ_SLOT(r5, 0x20))(r5, KIND_GAMEPAD) != 2ull) {
        return 0x41Cu;
    }
    if (((TimestampFn)PZ_SLOT(r5, 0x28))(r5) < t2) {
        return 0x41Du;
    }
    if (!ReadingIs(r5, &kS2) || !ReadingIs(r2, &kS1)) {
        return 0x41Eu;
    }
    if (DeviceOf(r5) != dev0) {
        return 0x41Fu;
    }
    if (((RefFn)PZ_SLOT(r2, 0x08))(r2) != 2ul || ((RefFn)PZ_SLOT(r2, 0x10))(r2) != 1ul || ((RefFn)PZ_SLOT(r2, 0x10))(r2) != 0ul) {
        return 0x420u;
    }

    /* round 6: slot 0 S2, slot 2 S3 connected: the newest reading of any device is the one of slot 2 */
    r6 = NULL;
    if (Current(KIND_GAMEPAD, NULL, &r6) != 0 || r6 == NULL || r6 == r5) {
        return 0x421u;
    }
    dev2 = DeviceOf(r6);
    if (dev2 == NULL || dev2 == dev0 || !DeviceIdIs(dev2, 2u) || !ReadingIs(r6, &kS3)) {
        return 0x422u;
    }
    if (((SequenceFn)PZ_SLOT(r6, 0x20))(r6, KIND_GAMEPAD) != 1ull) {
        return 0x423u; /* sequence numbers are per device */
    }
    if (((RefFn)PZ_SLOT(r6, 0x10))(r6) != 0ul) {
        return 0x424u;
    }

    /* round 7: asking for slot 0 by its device: its latest reading, the one held */
    r4 = NULL;
    if (Current(KIND_GAMEPAD, dev0, &r4) != 0 || r4 != r5) {
        return 0x425u;
    }
    if (((RefFn)PZ_SLOT(r4, 0x10))(r4) != 1ul) {
        return 0x426u; /* r5 stays held to the end of the program */
    }

    /* round 8: slot 0 gone */
    out = (void*)1;
    if (Current(KIND_GAMEPAD, dev0, &out) != DEVICE_DISCONNECTED_HR || out != NULL) {
        return 0x427u;
    }
    /* round 9 */
    if (((StatusFn)PZ_SLOT(dev0, 0x20))(dev0) != 0u) {
        return 0x428u;
    }
    /* round 10: slot 2 is connected but a keyboard reading is not offered */
    out = (void*)1;
    if (Current(KIND_KEYBOARD, NULL, &out) != READING_NOT_FOUND_HR || out != NULL) {
        return 0x429u;
    }
    out = (void*)1;
    if (Current(KIND_GAMEPAD, (void*)8, &out) != E_INVALIDARG_HR || out != NULL) {
        return 0x42Au;
    }
    /* the reading the title holds still answers after its device is gone */
    if (!ReadingIs(r5, &kS2)) {
        return 0x42Bu;
    }
    return 0u;
}

/* Methods the first increment does not implement answer "not implemented" and are recorded once. */
static DWORD StepGaps(void) {
    void* r;
    void* dev2;
    void* out = NULL;
    GUID unused = kIidUnknown;

    /* a reading to call the other slots on, and the device of slot 2 (connected for the rest of the run) */
    if (Current(KIND_GAMEPAD, NULL, &r) != 0 || r == NULL) {
        return 0x430u;
    }
    dev2 = DeviceOf(r);
    if (dev2 == NULL || !DeviceIdIs(dev2, 2u)) {
        return 0x431u;
    }
    /* input: next reading (0x28), twice; register device callback (0x48); unregister callback (0x68) */
    if (((UnimplementedFn)PZ_SLOT(g_in, 0x28))(g_in) != E_NOTIMPL_HR || ((UnimplementedFn)PZ_SLOT(g_in, 0x28))(g_in) != E_NOTIMPL_HR) {
        return 0x432u;
    }
    if (((UnimplementedFn)PZ_SLOT(g_in, 0x48))(g_in) != E_NOTIMPL_HR) {
        return 0x433u;
    }
    if (((FlagFn)PZ_SLOT(g_in, 0x68))(g_in) != 0) {
        return 0x434u; /* a flag: not stopped */
    }
    /* device: battery state (0x28) */
    if (((UnimplementedFn)PZ_SLOT(dev2, 0x28))(dev2) != E_NOTIMPL_HR) {
        return 0x435u;
    }
    /* reading: a count of another kind (0x38): none */
    if (((CountFn)PZ_SLOT(r, 0x38))(r) != 0u) {
        return 0x436u;
    }
    /* reading and device: no other interface */
    if (((QueryFn)PZ_SLOT(r, 0x00))(r, &unused, &out) != E_NOINTERFACE_HR || out != NULL) {
        return 0x437u;
    }
    if (((RefFn)PZ_SLOT(r, 0x10))(r) != 0ul) {
        return 0x438u;
    }
    return 0u;
}

DWORD __stdcall ConsoleInputEntry(void) {
    DWORD step = StepInterface();
    if (step == 0u) {
        step = StepReadings();
    }
    if (step == 0u) {
        step = StepGaps();
    }
    if (step != 0u) {
        return step;
    }
    return ((RefFn)PZ_SLOT(g_in, 0x10))(g_in) == 0ul ? 0x7001u : 0x4FFu;
}

#endif
