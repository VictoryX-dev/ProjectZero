// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-063 / ADR-064: the console command list methods that bind pipeline states, root signatures and
// root arguments, and that draw and dispatch.
//
// Slots and argument shapes follow ReVIctory (https://github.com/ReTerryDavis/ReVIctory,
// GPL-3.0-or-later, commit 22c60db): crates/victory-gpu/src/list.rs (`METHODS`: 0x60 instanced draw,
// 0x68 indexed draw, 0x70 dispatch, 0xc8 `set_pipeline`, 0x108 / 0x110 the root signatures, 0x118 /
// 0x120 `state::compute_table` / `graphics_table`, 0x128 / 0x130 `compute_constant` /
// `graphics_constant`, 0x138 / 0x140 `compute_constants` / `graphics_constants`, 0x148-0x170
// `compute_view` / `graphics_view` for constant buffer, shader resource and unordered access views).
// The argument shapes are those of the desktop methods in the same order. Adapted to C++ for this
// runtime; no file of that project is copied.
//
// Differences from ReVIctory, and why: ReVIctory keeps a CPU-side draw-state cache (draw.rs) because its
// shaders are translated to its own root layout and its title memory lives on the CPU; it ignores the
// title's root signatures. Here the guest's shaders run as their own DXIL (path A), so the guest's root
// signature is the host root signature, and every method forwards to the host list at once: pipeline
// states and root signatures become their host objects (held by the list's allocator until it is reset,
// as resources are), descriptor table handles (descriptor memory addresses) become the host GPU handles
// of the same index in the heap's shader-visible host heap, and root view addresses (console addresses)
// become host GPU addresses of the buffers they lie in. What names no live object of the device, or an
// address in no live buffer, is recorded and the command is not recorded on the host.

#include "console_internal.hpp"

namespace pz::abi::console_gpu {

namespace detail {

namespace {

ListObject* list(void* self) noexcept {
    return static_cast<ListObject*>(self);
}

std::string list_text(const char* method, const char* what) {
    return std::string{"d3d12_xs command list "} + method + ": " + what;
}

void count_draw() noexcept {
    if (Impl* const im = active(); im != nullptr) {
        std::lock_guard lk{im->mu};
        ++im->stats.draws_recorded;
    }
}

// The host root signature of the live root signature `root` (held for `l`), or null with `why` set.
// Null stays null (no root signature). Caller holds mu.
bool root_locked(Impl* im, ListObject* l, void* root, const char* method, ID3D12RootSignature** out,
                 std::string& why) {
    *out = nullptr;
    if (root == nullptr) {
        return true;
    }
    RootSignatureObject* const r = live_root_signature_locked(im, root);
    if (r == nullptr) {
        why = list_text(method, "an object that is not a live root signature (not recorded)");
        return false;
    }
    hold_host_locked(l, r->host);
    *out = r->host;
    return true;
}

void set_root_signature(void* self, void* root, bool compute) noexcept {
    const char* const method = compute ? "SetComputeRootSignature" : "SetGraphicsRootSignature";
    ListObject* const l = list(self);
    Impl* const im = active();
    if (im == nullptr || !recording(l, method)) {
        return;
    }
    ID3D12RootSignature* host = nullptr;
    try {
        Later later;
        std::lock_guard lk{im->mu};
        if (!root_locked(im, l, root, method, &host, later.line)) {
            return;
        }
    } catch (...) {
        return;
    }
    if (compute) {
        l->host->SetComputeRootSignature(host);
    } else {
        l->host->SetGraphicsRootSignature(host);
    }
}

// A descriptor table's first descriptor: the console handle is the address of a descriptor in a
// shader-visible view or sampler heap; the host handle is the same index of its shader-visible host heap.
void set_table(void* self, UINT index, UINT64 handle, bool compute) noexcept {
    const char* const method = compute ? "SetComputeRootDescriptorTable" : "SetGraphicsRootDescriptorTable";
    ListObject* const l = list(self);
    Impl* const im = active();
    if (im == nullptr || !recording(l, method)) {
        return;
    }
    D3D12_GPU_DESCRIPTOR_HANDLE host{};
    try {
        Later later;
        std::lock_guard lk{im->mu};
        std::uint32_t at = 0;
        const DescriptorHeapObject* const h = heap_of_locked(im, handle, 1u, &at);
        if (h == nullptr) {
            later.line = list_text(method, "a handle in no descriptor heap of the device (not recorded)");
            return;
        }
        if (h->host_gpu == nullptr) {
            later.line = list_text(method, "a handle in a descriptor heap that is not shader-visible (not recorded)");
            return;
        }
        host.ptr = h->host_gpu->GetGPUDescriptorHandleForHeapStart().ptr +
                   static_cast<UINT64>(at) * static_cast<UINT64>(h->host_increment);
    } catch (...) {
        return;
    }
    if (compute) {
        l->host->SetComputeRootDescriptorTable(index, host);
    } else {
        l->host->SetGraphicsRootDescriptorTable(index, host);
    }
}

enum class RootView { kConstantBuffer, kShaderResource, kUnorderedAccess };

// A root view: the console address of a buffer as its host GPU address (the buffer held).
void set_root_view(void* self, UINT index, UINT64 address, RootView kind, bool compute) noexcept {
    static constexpr const char* kNames[2][3] = {
        {"SetGraphicsRootConstantBufferView", "SetGraphicsRootShaderResourceView", "SetGraphicsRootUnorderedAccessView"},
        {"SetComputeRootConstantBufferView", "SetComputeRootShaderResourceView", "SetComputeRootUnorderedAccessView"}};
    const char* const method = kNames[compute ? 1 : 0][static_cast<int>(kind)];
    ListObject* const l = list(self);
    Impl* const im = active();
    if (im == nullptr || !recording(l, method)) {
        return;
    }
    std::uint64_t host = 0;
    try {
        Later later;
        std::lock_guard lk{im->mu};
        // A root view has no size: the address must lie in a live buffer.
        if (!translate_locked(im, l, address, 1u, method, &host, later.line)) {
            return;
        }
    } catch (...) {
        return;
    }
    ID3D12GraphicsCommandList* const h = l->host;
    switch (kind) {
    case RootView::kConstantBuffer:
        compute ? h->SetComputeRootConstantBufferView(index, host) : h->SetGraphicsRootConstantBufferView(index, host);
        break;
    case RootView::kShaderResource:
        compute ? h->SetComputeRootShaderResourceView(index, host) : h->SetGraphicsRootShaderResourceView(index, host);
        break;
    case RootView::kUnorderedAccess:
        compute ? h->SetComputeRootUnorderedAccessView(index, host) : h->SetGraphicsRootUnorderedAccessView(index, host);
        break;
    }
}

}  // namespace

// ---- draws and dispatch (list.rs `state::draw`, `draw_indexed`, `dispatch`) ------------------------------

// 0x60 DrawInstanced(vertices per instance, instances, first vertex, first instance).
void WINAPI list_draw(void* self, UINT vertices, UINT instances, UINT first_vertex, UINT first_instance) noexcept {
    ListObject* const l = list(self);
    if (recording(l, "DrawInstanced")) {
        l->host->DrawInstanced(vertices, instances, first_vertex, first_instance);
        title_draw(l);
        count_draw();
    }
}

// 0x68 DrawIndexedInstanced(indices per instance, instances, first index, base vertex, first instance).
void WINAPI list_draw_indexed(void* self, UINT indices, UINT instances, UINT first_index, INT base_vertex,
                              UINT first_instance) noexcept {
    ListObject* const l = list(self);
    if (recording(l, "DrawIndexedInstanced")) {
        l->host->DrawIndexedInstanced(indices, instances, first_index, base_vertex, first_instance);
        title_draw(l);
        count_draw();
    }
}

// 0x70 Dispatch(x, y, z).
void WINAPI list_dispatch(void* self, UINT x, UINT y, UINT z) noexcept {
    ListObject* const l = list(self);
    if (recording(l, "Dispatch")) {
        l->host->Dispatch(x, y, z);
        title_draw(l);
        count_draw();
        if (Impl* const im = active(); im != nullptr) {
            std::lock_guard lk{im->mu};
            ++im->stats.dispatches_recorded;
        }
    }
}

// ---- pipeline state and root signatures (list.rs `set_pipeline`, 0x108 / 0x110) -------------------------

// 0xc8 SetPipelineState(pipeline): the host pipeline, held for the list.
void WINAPI list_set_pipeline(void* self, void* pipeline) noexcept {
    constexpr const char* kMethod = "SetPipelineState";
    ListObject* const l = list(self);
    Impl* const im = active();
    if (im == nullptr || !recording(l, kMethod)) {
        return;
    }
    ID3D12PipelineState* host = nullptr;
    try {
        Later later;
        std::lock_guard lk{im->mu};
        PipelineObject* const p = live_pipeline_locked(im, pipeline);
        if (p == nullptr) {
            later.line = list_text(kMethod, "an object that is not a live pipeline state (not recorded)");
            return;
        }
        hold_host_locked(l, p->host);
        host = p->host;
    } catch (...) {
        return;
    }
    l->host->SetPipelineState(host);
}

void WINAPI list_compute_root_signature(void* self, void* root) noexcept {
    set_root_signature(self, root, true);
}

void WINAPI list_graphics_root_signature(void* self, void* root) noexcept {
    set_root_signature(self, root, false);
}

// ---- root arguments (list.rs `state::*_table`, `*_constant(s)`, `*_view`) -------------------------------

void WINAPI list_compute_table(void* self, UINT index, UINT64 handle) noexcept {
    set_table(self, index, handle, true);
}

void WINAPI list_graphics_table(void* self, UINT index, UINT64 handle) noexcept {
    set_table(self, index, handle, false);
}

void WINAPI list_compute_constant(void* self, UINT index, UINT value, UINT offset) noexcept {
    ListObject* const l = list(self);
    if (recording(l, "SetComputeRoot32BitConstant")) {
        l->host->SetComputeRoot32BitConstant(index, value, offset);
    }
}

void WINAPI list_graphics_constant(void* self, UINT index, UINT value, UINT offset) noexcept {
    ListObject* const l = list(self);
    if (recording(l, "SetGraphicsRoot32BitConstant")) {
        l->host->SetGraphicsRoot32BitConstant(index, value, offset);
    }
}

void WINAPI list_compute_constants(void* self, UINT index, UINT count, const void* values, UINT offset) noexcept {
    ListObject* const l = list(self);
    if (!recording(l, "SetComputeRoot32BitConstants")) {
        return;
    }
    if (values == nullptr && count != 0u) {
        note(list_text("SetComputeRoot32BitConstants", "no values (not recorded)"));
        return;
    }
    l->host->SetComputeRoot32BitConstants(index, count, values, offset);
}

void WINAPI list_graphics_constants(void* self, UINT index, UINT count, const void* values, UINT offset) noexcept {
    ListObject* const l = list(self);
    if (!recording(l, "SetGraphicsRoot32BitConstants")) {
        return;
    }
    if (values == nullptr && count != 0u) {
        note(list_text("SetGraphicsRoot32BitConstants", "no values (not recorded)"));
        return;
    }
    l->host->SetGraphicsRoot32BitConstants(index, count, values, offset);
}

void WINAPI list_compute_cbv(void* self, UINT index, UINT64 address) noexcept {
    set_root_view(self, index, address, RootView::kConstantBuffer, true);
}

void WINAPI list_graphics_cbv(void* self, UINT index, UINT64 address) noexcept {
    set_root_view(self, index, address, RootView::kConstantBuffer, false);
}

void WINAPI list_compute_srv(void* self, UINT index, UINT64 address) noexcept {
    set_root_view(self, index, address, RootView::kShaderResource, true);
}

void WINAPI list_graphics_srv(void* self, UINT index, UINT64 address) noexcept {
    set_root_view(self, index, address, RootView::kShaderResource, false);
}

void WINAPI list_compute_uav(void* self, UINT index, UINT64 address) noexcept {
    set_root_view(self, index, address, RootView::kUnorderedAccess, true);
}

void WINAPI list_graphics_uav(void* self, UINT index, UINT64 address) noexcept {
    set_root_view(self, index, address, RootView::kUnorderedAccess, false);
}

}  // namespace detail

}  // namespace pz::abi::console_gpu
