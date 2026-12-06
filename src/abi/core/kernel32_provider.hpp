// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// KERNEL32 process/startup set (spec section 3): interposed process identity, startup, exit,
// guest threads, cancellable waits, FLS, sandboxed file queries; pure helpers forwarded to the
// host; everything else in KERNEL32/KERNELBASE/api-ms-win-core-*/ntdll rejected.

#include "pz/abi/abi_provider.hpp"

namespace pz::abi::detail {

class GuestRuntime;

// Resolves the internal runtime of the GuestProcess behind ctx.process (nullptr otherwise).
[[nodiscard]] GuestRuntime* runtime_from_context(const AbiProviderContext& ctx) noexcept;

class Kernel32ProcessProvider final : public AbiProvider {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return "pz_kernel32"; }
    [[nodiscard]] core::Status attach(const AbiProviderContext& ctx) noexcept override;
    void on_guest_process_exit() noexcept override;

private:
    GuestRuntime* rt_{nullptr};
};

}  // namespace pz::abi::detail
