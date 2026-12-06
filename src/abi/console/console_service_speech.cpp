// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-064: the speech synthesis area: a title's narration, as a machine with no speech engine answers it.
// Adapted to C++ from ReVIctory (GPL-3.0-or-later, commit 22c60db, crates/victory-hle/src/modules/speech.rs:
// the object table and the semantics of the voice and synthesizer methods). The object is the accessibility
// one (closed captions, high contrast, speech to text and synthesis share it); only synthesis is served.
//
// No audio is produced and none is pretended. ReVIctory answers every stream request with a valid WAVE file
// of no samples, so that the title plays silence and goes on; this area does not hand out such a stream,
// because an empty WAVE file would say that speech was produced. It says that there is no voice instead.
//
// Implemented (one object, asked under the accessibility provider id and its interface id):
//   0x40 voice enumeration (context, callback): succeeds and the callback never runs - no voice is installed,
//        which is true: this runtime has no speech engine.
//   0x48 synthesizer creation: succeeds with a handle of this area (a synthesizer with no voices holds
//        nothing, as in ReVIctory); 0x50 closing it succeeds for that handle and fails with E_INVALIDARG for
//        any other.
// Failing with E_NOTIMPL and recorded as a gap, once each:
//   0x58 / 0x60 selecting the default or a custom voice: no voice is installed, none can be selected.
//   0x68 / 0xa8 creating an audio stream from text or from SSML: no audio is produced; `out` is cleared.
// Every other slot is a recorded gap (the closed caption, high contrast and speech-to-text slots, and the
// stream close / size / data slots, which no stream handed out by this area could reach).

#include "console_service_internal.hpp"

namespace pz::abi::console_services::detail {

namespace {

// The synthesizer handle: a fixed address of this area (it holds nothing).
const char g_synthesizer = 0;

HRESULT WINAPI speech_query_interface(void* self, const GUID* iid, void** out) noexcept {
    std::size_t n = 0;
    const GUID* const* known = speech_iids(&n);
    return query_interface_impl(self, iid, out, known, n);
}

// 0x40 enumerate voices(context, callback): no voice is installed, so the callback never runs.
HRESULT WINAPI speech_enumerate_voices(void* /*self*/, void* /*context*/, const void* /*callback*/) noexcept {
    return S_OK;
}

// 0x48 create a synthesizer(out handle)
HRESULT WINAPI speech_create(void* /*self*/, const void** out) noexcept {
    if (out == nullptr) {
        return kEInvalidArg;
    }
    *out = &g_synthesizer;
    return S_OK;
}

// 0x50 close a synthesizer(handle)
HRESULT WINAPI speech_close(void* /*self*/, const void* handle) noexcept {
    return handle == &g_synthesizer ? S_OK : kEInvalidArg;
}

// 0x58 set the default voice(synthesizer, voice) and 0x60 a custom voice(synthesizer, voice id)
HRESULT WINAPI speech_set_voice(void* /*self*/, const void* /*synthesizer*/, const void* /*voice*/) noexcept {
    gap("speech synthesis: no voice is installed, a voice cannot be selected");
    return kENotImpl;
}

// 0x68 stream from text(synthesizer, text, out stream) and 0xa8 from SSML (same arguments)
HRESULT WINAPI speech_create_stream(void* /*self*/, const void* /*synthesizer*/, const char* /*words*/, const void** out) noexcept {
    gap("speech synthesis: no audio is produced (no speech engine), a stream cannot be created");
    if (out != nullptr) {
        *out = nullptr;
    }
    return kENotImpl;
}

}  // namespace

const void* const* speech_table() noexcept {
    static const std::array<const void*, kTableSlots> table = [] {
        auto t = all_missing<kAreaSpeech>();
        t[0] = slot(&speech_query_interface);
        t[1] = slot(&add_ref);
        t[2] = slot(&release);
        t[8] = slot(&speech_enumerate_voices);  // 0x40
        t[9] = slot(&speech_create);            // 0x48
        t[10] = slot(&speech_close);            // 0x50
        t[11] = slot(&speech_set_voice);        // 0x58
        t[12] = slot(&speech_set_voice);        // 0x60
        t[13] = slot(&speech_create_stream);    // 0x68 from text
        t[21] = slot(&speech_create_stream);    // 0xa8 from SSML
        return t;
    }();
    return table.data();
}

}  // namespace pz::abi::console_services::detail
