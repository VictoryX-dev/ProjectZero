// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// DIAGNOSTIC pipe / bank XOR addressing (ConsoleRuntimeConfig::diagnostic_swizzle, the shared configuration's
// diagnostics.textureSwizzle): explicitly supplied parameters, not verified against console hardware and never
// derived from the console profile, applied to the console layouts this runtime makes - the device's layout answers
// and textures in the title's own memory (console_layout.cpp console_texture()) and xg_xs.dll's texture computers
// (console_xg.cpp). Without them every pipe / bank XOR layout keeps its sizes and stays unaddressable, as before.
// Defined in console_layout.cpp.

#include <string>

#include "pz/graphics/console_texture_layout.hpp"

namespace pz::abi::console_gpu::detail {

// Sets desc.pipes and desc.pipe_bank_xor[0] (the first plane only: no stencil-plane XOR is taken) from the active
// provider's diagnostic parameters when `desc` is a single-sampled layout in a pipe / bank XOR mode that takes its
// base XOR. When it is not applied for any other reason than the setting being off or the mode having no XOR, the
// reason is recorded once with `who` (the gap's prefix). Applying them records nothing (the gate report carries the
// run's diagnostic marker); the layouts addressed under them are counted by diagnostic_swizzle_made().
bool apply_diagnostic_swizzle(graphics::console_texture::TextureDesc& desc, const std::string& who);

// After make_texture() of a description apply_diagnostic_swizzle() applied to: counts the layout when its first plane
// became addressable, and records once what stays unsupported (a mode without an address equation here, the stencil
// plane of a depth / stencil texture).
void diagnostic_swizzle_made(const graphics::console_texture::Texture& t, const std::string& who);

}  // namespace pz::abi::console_gpu::detail
