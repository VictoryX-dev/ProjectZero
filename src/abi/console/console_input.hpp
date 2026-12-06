// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// ADR-064: the input interface a console title gets from gameinput.dll (first increment: polling the
// gamepad). The title imports the module by ordinal 1 (GameInputCreate), polls readings from the
// interface object and reads the gamepad state from a reading (ReVIctory, GPL-3.0-or-later, commit
// 22c60db, crates/victory-hle/src/modules/gameinput.rs). The state of the host's controllers comes from
// a ConsoleInputSource (pz/abi/console_input.hpp).
//
// ConsoleInput owns every input object of one guest process. The console runtime provider creates it
// in attach(), registers console_input_create_address() for gameinput.dll!#1, and destroys it in
// on_guest_process_exit(). A method that is not implemented answers with an explicit status and is
// recorded once (gaps()); nothing answers success for work it did not do.
//
// One ConsoleInput may be active in a host process at a time (the entry point is a context-free
// function pointer).

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "pz/abi/console_input.hpp"

namespace pz::abi::console_input {

struct InputStats {
    std::uint64_t interface_requests{0};  // GameInputCreate calls answered with the interface
    std::uint64_t readings_handed{0};     // current-reading calls answered with a reading
    std::uint64_t no_reading_results{0};  // ... answered "no reading" or "device disconnected"
    std::uint64_t method_gap_calls{0};    // calls to a method that is not implemented
    std::uint64_t readings_open{0};       // references to readings the title holds (released: 0)
};

class ConsoleInput {
public:
    // `source`: not owned, must outlive this object; null: the default (XInput) source, owned here.
    explicit ConsoleInput(ConsoleInputSource* source);
    ~ConsoleInput();
    ConsoleInput(const ConsoleInput&) = delete;
    ConsoleInput& operator=(const ConsoleInput&) = delete;

    // Makes this the instance the entry point and the methods act on. False if another one is active.
    [[nodiscard]] bool activate() noexcept;

    [[nodiscard]] InputStats stats() const;
    // "input method at table offset 0x48 not implemented" and the like, first-called order, each once.
    [[nodiscard]] std::vector<std::string> gaps() const;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

// gameinput.dll!GameInputCreate (ordinal 1): the address the provider registers.
[[nodiscard]] std::uintptr_t console_input_create_address() noexcept;

}  // namespace pz::abi::console_input
