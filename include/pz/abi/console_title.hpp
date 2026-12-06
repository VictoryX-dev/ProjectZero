// SPDX-License-Identifier: GPL-3.0-or-later
// What a console title says about itself: MicrosoftGame.config beside its executable (the title's own
// file, an XML document whose root element is Game). The runtime reads from it the title id (the
// game area reports it), the store id and the size of the persistent local storage the title asks
// for. Nothing else of the file is interpreted, and the file is never written.
//
// The reader is adapted to C++ from ReVIctory (GPL-3.0-or-later, commit 22c60db,
// crates/victory-hle/src/runtime.rs: `Title::from_manifest`, `elements`, `field_text`, `tag_end`):
// a small scanner, not an XML parser - elements by their path from the root with their text up to the
// first child, comments inside a value skipped, the five predefined entities decoded; declarations,
// CDATA sections and attributes skipped. A malformed document yields what was readable before the
// damage; a field that is absent or not a number is 0 / empty.
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace pz::abi {

inline constexpr std::wstring_view kConsoleTitleManifestName = L"MicrosoftGame.config";

struct ConsoleTitleManifest {
    // Game/TitleId: up to eight hexadecimal digits. 0: absent or not such a number.
    std::uint32_t title_id{0};
    // Game/StoreId (empty: absent).
    std::string store_id{};
    // Game/PersistentLocalStorage/SizeMB in bytes. 0: absent or not a decimal number.
    std::uint64_t persistent_storage_bytes{0};
};

[[nodiscard]] ConsoleTitleManifest parse_console_title_manifest(std::string_view text);

// Reads `file` (UTF-8, or UTF-16 little endian with a byte-order mark). Empty: there is no such file,
// it cannot be read, or it is larger than 1 MiB.
[[nodiscard]] std::optional<ConsoleTitleManifest> load_console_title_manifest(const std::filesystem::path& file);

}  // namespace pz::abi
