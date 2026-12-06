// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Diagnostics of the private runtime's host-process-wide wait tables (ADR-062). Both tables hold only nodes of
// guest threads that are inside a wait at that moment; once a guest process is torn down they are empty.

#include <cstddef>

namespace pz::abi {

// Contended lock waiters registered in the contended-lock table (X8), over all shards.
[[nodiscard]] std::size_t private_lock_waiters_registered() noexcept;
// Condition-variable waiters queued in the condition-variable table (V3B-1), over all shards.
[[nodiscard]] std::size_t private_cv_waiters_queued() noexcept;

}  // namespace pz::abi
