// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-063 / ADR-064: console command signatures (device slot 0x148) and the command list's indirect execution
// (ExecuteIndirect 0x1d8), over host command signatures.
//
// Layouts and slots after ReVIctory (GPL-3.0-or-later, commit 22c60db): crates/victory-gpu/src/signature.rs
// (the description - record stride, argument count, arguments of a type and up to three fields each, node
// mask - the creation's arguments (description, root signature, iid, out), SIGNATURE_IIDS, the 24-slot
// table), device.rs FUNCTIONS (0x148) and list.rs METHODS (0x1d8 `execute_indirect`: signature, maximum
// count, argument buffer and offset, count buffer and offset). Adapted to C++ for this runtime; no file of that
// project is copied.
//
// Where this differs from ReVIctory, and why: ReVIctory runs signatures of one draw / indexed draw / dispatch
// argument through its own indirect execution and drops the rest, and runs the console's single-pass dispatch
// (type 105) as a plain dispatch. Here a signature is a host command signature of the same stride and
// arguments, and ExecuteIndirect runs on the host list over the title's buffers (their host buffers, the lead
// of title-memory buffers added). Served argument types: draw, indexed draw, dispatch and root constants
// (whose records hold no address). Refused and recorded: arguments whose records hold console GPU addresses
// the host would read untranslated (vertex / index buffer views, root constant buffer / shader resource /
// unordered access views), rays and mesh dispatches, the console's own types (105 among them: what its
// signature flags select is not known), a node mask, a root signature that is not live; buffers that are not
// live at execution.

#include "console_internal.hpp"

#include <new>
#include <string>
#include <vector>

namespace pz::abi::console_gpu {

namespace detail {

namespace {

// ID3D12CommandSignature, then the device child's (signature.rs SIGNATURE_IIDS).
constexpr std::array<GUID, 4> kCommandSignatureIids = {{
    {0xc36a797cu, 0xec80u, 0x4f0au, {0x89u, 0x85u, 0xa7u, 0xb2u, 0x47u, 0x50u, 0x82u, 0xd1u}},
    kPageableIids[0],
    kPageableIids[1],
    kPageableIids[2],
}};
constexpr std::size_t kCommandSignatureSlots = 24u;  // signature.rs FUNCTIONS: Table<24>

CommandSignatureObject* signature(void* self) noexcept {
    return static_cast<CommandSignatureObject*>(self);
}

HRESULT WINAPI signature_query_interface(void* self, const GUID* iid, void** out) noexcept {
    return answer(kCommandSignature, iid, is_one_of(iid, kCommandSignatureIids) ? self : nullptr, out);
}

// object.rs `release_boxed`. Recorded commands hold the host signature themselves (hold_host_locked).
ULONG WINAPI signature_release(void* self) noexcept {
    const auto [left, last] = drop_ref(self);
    if (!last) {
        return left;
    }
    Impl* const im = active();
    if (im == nullptr) {
        return 0u;
    }
    CommandSignatureObject* const s = signature(self);
    {
        std::lock_guard lk{im->mu};
        if (im->command_signatures.erase(s) == 0u) {
            return 0u;
        }
        erase_private_data_locked(im, self);
    }
    s->host->Release();
    delete s;
    return 0u;
}

// signature.rs FUNCTIONS: IUnknown 3, object 4, device child 1.
const std::array<Slot, kCommandSignatureSlots> kCommandSignatureTable = [] {
    auto f = d3d12_object_table<kCommandSignature>(std::make_index_sequence<kCommandSignatureSlots>{});
    f[0] = slot(&signature_query_interface);
    f[2] = slot(&signature_release);
    f[7] = slot(&child_get_device);  // 0x38 GetDevice
    return f;
}();

// Whether the host runs an argument of `type` as the console does; else why not.
bool served(UINT type, bool& root_argument, std::string& why) {
    switch (type) {
    case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW:
    case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED:
    case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH:
        return true;
    case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT:
        root_argument = true;
        return true;
    case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW:
    case D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW:
    case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
    case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
    case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW:
        why = "argument type " + std::to_string(type) +
              " is not implemented (its records hold console GPU addresses the host would read untranslated)";
        return false;
    default:
        why = "argument type " + std::to_string(type) + " is not implemented";
        return false;
    }
}

}  // namespace

void free_command_signatures(Impl* im) noexcept {
    for (CommandSignatureObject* s : im->command_signatures) {
        s->host->Release();
        delete s;
    }
    im->command_signatures.clear();
}

// 0x148 CreateCommandSignature(desc, root signature, iid, out) - signature.rs `create`: a host command
// signature of the same stride and arguments; the host root signature of the title's when an argument
// changes root arguments.
HRESULT WINAPI device_create_command_signature(void* /*self*/, const D3D12_COMMAND_SIGNATURE_DESC* desc, void* root,
                                               const GUID* iid, void** out) noexcept {
    constexpr const char* kMethod = "d3d12_xs device CreateCommandSignature (0x148): ";
    if (desc == nullptr || (desc->NumArgumentDescs != 0u && desc->pArgumentDescs == nullptr)) {
        return E_INVALIDARG;
    }
    if (!is_one_of(iid, kCommandSignatureIids)) {
        return answer(kCommandSignature, iid, nullptr, out);
    }
    if (out != nullptr) {
        *out = nullptr;
    }
    Impl* const im = active();
    if (im == nullptr || im->host == nullptr) {
        return E_UNEXPECTED;
    }
    try {
        bool root_argument = false;
        std::string why;
        for (UINT i = 0; i < desc->NumArgumentDescs; ++i) {
            if (!served(static_cast<UINT>(desc->pArgumentDescs[i].Type), root_argument, why)) {
                note(std::string{kMethod} + why + " (not made)");
                return E_NOTIMPL;
            }
        }
        if (desc->NodeMask > 1u) {
            note(std::string{kMethod} + "node mask " + hex32(desc->NodeMask) + " (the device has one node; not made)");
            return E_INVALIDARG;
        }
        ComPtr<ID3D12RootSignature> host_root;
        if (root_argument) {
            std::lock_guard lk{im->mu};
            RootSignatureObject* const r = live_root_signature_locked(im, root);
            if (r == nullptr) {
                note(std::string{kMethod} + "root arguments without a live root signature (not made)");
                return E_INVALIDARG;
            }
            host_root = r->host;
        }
        D3D12_COMMAND_SIGNATURE_DESC hd = *desc;
        hd.NodeMask = 0u;
        ComPtr<ID3D12CommandSignature> host;
        if (const HRESULT hr = im->host->CreateCommandSignature(&hd, host_root.Get(), IID_PPV_ARGS(&host)); FAILED(hr)) {
            note(std::string{kMethod} + "the host refused the command signature (" +
                 hex32(static_cast<std::uint32_t>(hr)) + "; not made)");
            return hr;
        }
        if (out == nullptr) {
            return S_FALSE;  // asked only whether creation would succeed
        }
        auto* s = new (std::nothrow) CommandSignatureObject{};
        if (s == nullptr) {
            return E_OUTOFMEMORY;
        }
        s->object.functions = kCommandSignatureTable.data();
        s->stride = desc->ByteStride;
        s->host = host.Detach();
        {
            std::lock_guard lk{im->mu};
            im->command_signatures.insert(s);
        }
        return answer(kCommandSignature, iid, s, out);
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

// 0x1d8 ExecuteIndirect(signature, maximum count, arguments, offset, count buffer, count offset) - list.rs
// `execute_indirect`: the host's indirect execution over the title's buffers. Counted as one draw.
void WINAPI list_execute_indirect(void* self, void* sig, UINT max, void* arguments, UINT64 offset, void* count,
                                  UINT64 count_offset) noexcept {
    constexpr const char* kMethod = "ExecuteIndirect";
    auto* const l = static_cast<ListObject*>(self);
    Impl* const im = active();
    if (im == nullptr || !recording(l, kMethod)) {
        return;
    }
    ID3D12CommandSignature* host = nullptr;
    ID3D12Resource* args = nullptr;
    ID3D12Resource* counter = nullptr;
    try {
        Later later;
        std::lock_guard lk{im->mu};
        auto* const s = signature(sig);
        if (sig == nullptr || !im->command_signatures.contains(s)) {
            later.line = std::string{"d3d12_xs command list "} + kMethod +
                         ": an object that is not a live command signature (not recorded)";
            return;
        }
        ResourceObject* const a = live_resource_locked(im, arguments);
        ResourceObject* const c = count != nullptr ? live_resource_locked(im, count) : nullptr;
        if (a == nullptr || a->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
            (count != nullptr && (c == nullptr || c->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER))) {
            later.line = std::string{"d3d12_xs command list "} + kMethod +
                         ": an argument or count buffer that is not a live buffer (not recorded)";
            return;
        }
        hold_host_locked(l, s->host);
        hold_host_locked(l, a->host);
        host = s->host;
        args = a->host;
        offset += a->lead;  // ResourceObject::lead
        if (c != nullptr) {
            hold_host_locked(l, c->host);
            counter = c->host;
            count_offset += c->lead;
        }
        ++im->stats.draws_recorded;
    } catch (...) {
        return;
    }
    l->host->ExecuteIndirect(host, max, args, offset, counter, counter != nullptr ? count_offset : 0u);
}

}  // namespace detail

}  // namespace pz::abi::console_gpu
