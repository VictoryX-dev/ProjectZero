// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-064: the game-save area (XGameSave): a title keeps its saves as containers of named blobs, which this
// runtime stores on the host. Adapted to C++ from ReVIctory (GPL-3.0-or-later, commit 22c60db,
// crates/victory-hle/src/modules/xgamesave.rs: the object table, the provider / container / blob / update
// flow, the on-disk versions and the error codes; not its save profiles, backups, overlay or any cloud
// sync).
//
// One object is served, under two identifier pairs (see console_services.cpp). The title never sees a
// path: the runtime reads and writes the files itself, so this area needs nothing from the guest's file
// layer. What it works on is the embedder's data root (ConsoleRuntimeConfig::data_root ->
// TitleStorage::data_root), beside the persistent storage folder:
//
//   <data root>/<title id as 8 upper-case hex digits>/saves/<xuid, 16 hex digits>/<configuration>/<container>/v<N>/{manifest,0,1,..}
//
// <configuration> and <container> are the guest's names made safe: every byte that is not a letter, a
// digit, '-' or '_' becomes %XX (so no separator, dot, colon, stream marker or space ever reaches the
// host), the result is cut to 32 characters, and '~' plus a 64-bit FNV-1a hash of the exact name follows
// (names differing only in case or past the cut get different folders; a name such as CON is never a
// device name). No name of a blob ever becomes a file name: a version holds its blobs as files 0, 1, 2,
// ... and a `manifest` file with the exact container name, the display name and the blob names (length-
// prefixed), so what a title wrote comes back byte for byte. Container names are also validated as the
// public API documents them (path part: letters, digits, '_' and '/'; file part: letters, digits, '_',
// '.', '-', not ending in '.', no ".."; at most 256 characters): anything else is refused with
// E_GS_INVALID_CONTAINER_NAME. The one user's folder is its xuid (the constant the user area reports; a
// number of this runtime's own, not a host name or account).
//
// An update is all or nothing: a submit writes a complete new version (`v<N>.new`, unchanged blobs
// hard-linked - or copied - from the previous version, every file flushed to disk) and one directory
// rename commits it as `v<N>`; the highest committed version is the container. A failed submit, or
// one cut off by the process ending, leaves the old version or the new one, never a mix: leftovers
// (`.new` folders, versions older than the current one, a container renamed away for deletion) are
// removed the next time the container is looked at. Updates that were never submitted exist only in
// memory and leave nothing. A container exists once an update to it is submitted (creating the
// container handle writes nothing).
//
// The data root is the only place written to, and only after an initialisation succeeded, which
// creates just the provider's own folder. Without a data root, or with one inside the title's package
// (recorded once as a refusal), initialisation completes with E_GS_NO_ACCESS and nothing is created
// anywhere; no provider exists then, so the other methods get no valid handle and fail with E_INVALIDARG.
//
// Offline answers. There is no cloud copy of anything: provider initialisation completes at once,
// because it has nothing to download (the sync-on-demand argument changes nothing), and a container
// never "needs sync" - nothing is waiting for an upload that could not happen. This is the whole truth
// of an offline console: the local containers are the saves. The remaining quota is 256 MiB (the
// documented per-user and title allowance) less what the user's containers hold, or what the host disk
// still allows if that is less; an update may write 16 MiB at most (E_GS_UPDATE_TOO_BIG) and one that
// does not fit the quota fails with E_GS_QUOTA_EXCEEDED, on a full disk with E_GS_OUT_OF_LOCAL_STORAGE.
// The quota is independent of the persistent-storage quota of the manifest.
//
// Implemented (table offsets): 0x20 / 0x28 initialise the provider (async), 0x30 close it, 0x40 / 0x48
// remaining quota, 0x58 / 0x60 delete a container, 0x68 container info (the callback does not run for a
// container that is not there), 0x70 enumerate containers, 0x80 create the container handle, 0x88 close
// it, 0x98 enumerate blobs by prefix, 0xa0 read blobs into the title's buffer, 0xa8 / 0xb0 read blobs
// (async), 0xb8 create an update, 0xc0 close it, 0xc8 write a blob, 0xd0 delete a blob, 0xe0 / 0xe8
// submit (async). Not implemented, recorded gaps when a title calls them: the blocking forms of
// initialise (0x18), quota (0x38), delete (0x50) and submit (0xd8), containers by name prefix (0x78),
// all blob info of a container (0x90), and every slot beyond 0xe8.
//
// Handles (provider, container, update) are addresses of objects this area owns and checks against its
// tables: a handle that is not a live one of this run (null, closed, garbage, from an earlier guest
// process) fails with E_INVALIDARG instead of being followed.

#include "console_service_internal.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <map>

namespace pz::abi::console_services {

namespace fs = std::filesystem;

struct GameSaveState {
    struct Provider {
        fs::path root;
    };
    struct Container {
        std::string name;
        fs::path dir;
    };
    struct Update {
        std::string name;
        fs::path dir;
        std::optional<std::string> display;
        // Blob writes (a value) and deletions (nullopt); the last call for a name wins.
        std::map<std::string, std::optional<std::vector<std::uint8_t>>> changes;
        std::uint64_t pending{0};  // bytes of the writes in `changes`
    };

    std::mutex handles_mu;  // leaf lock: the three tables below
    std::map<const void*, std::unique_ptr<Provider>> providers;
    std::map<const void*, std::unique_ptr<Container>> containers;
    std::map<const void*, std::unique_ptr<Update>> updates;
    std::mutex saves_mu;  // every operation on the files, so none sees another's half-made version
};

void GameSaveStateDeleter::operator()(GameSaveState* s) const noexcept {
    delete s;
}

namespace detail {

std::unique_ptr<GameSaveState, GameSaveStateDeleter> create_game_save_state() {
    return std::unique_ptr<GameSaveState, GameSaveStateDeleter>{new GameSaveState{}};
}

namespace {

// The public API's error codes (xgamesave.rs).
constexpr HRESULT kInvalidContainerName = static_cast<HRESULT>(0x80830001u);
constexpr HRESULT kNoAccess = static_cast<HRESULT>(0x80830002u);
constexpr HRESULT kOutOfLocalStorage = static_cast<HRESULT>(0x80830003u);
constexpr HRESULT kUpdateTooBig = static_cast<HRESULT>(0x80830005u);
constexpr HRESULT kQuotaExceeded = static_cast<HRESULT>(0x80830006u);
constexpr HRESULT kBufferTooSmall = static_cast<HRESULT>(0x80830007u);
constexpr HRESULT kBlobNotFound = static_cast<HRESULT>(0x80830008u);

constexpr std::uint64_t kQuota = 256ull << 20;  // per user and title, as documented
constexpr std::uint64_t kMaxUpdate = 16ull << 20;  // what one update may write in all, as documented
constexpr std::size_t kMaxContainerName = 256u;
// Bounds of this runtime on what a title passes (blob names, display names, configuration ids): they
// never reach a file name, the bound only keeps a runaway string from being read.
constexpr std::size_t kMaxText = 1024u;
constexpr std::size_t kMaxNamesPerCall = 1u << 20;
constexpr std::size_t kReadable = 32u;  // readable part of a folder name, at most (paths stay short)
constexpr std::uint64_t kXuid = 0x0009000000000001ull;  // the one user (console_service_user.cpp `kXuid`)
constexpr const wchar_t* kManifest = L"manifest";

using State = GameSaveState;

char g_init_identity = 0;
char g_quota_identity = 0;
char g_delete_identity = 0;
char g_read_identity = 0;
char g_submit_identity = 0;

State* state() noexcept {
    ConsoleServices::Impl* const im = active();
    return im != nullptr ? im->game_saves.get() : nullptr;
}

// ---- names -------------------------------------------------------------------------------------------

bool ascii_alnum(char c) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

// `name` as a file name: letters, digits, '-' and '_' stay, every other byte becomes %XX. The result
// never contains a dot, a separator, a colon or a space.
std::string file_name(std::string_view name) {
    std::string out;
    out.reserve(name.size());
    for (const char c : name) {
        if (ascii_alnum(c) || c == '-' || c == '_') {
            out.push_back(c);
        } else {
            char buf[8]{};
            (void)std::snprintf(buf, sizeof(buf), "%%%02X", static_cast<unsigned>(static_cast<unsigned char>(c)));
            out += buf;
        }
    }
    return out;
}

// A folder name for `name`: its safe form, cut short, then '~' and the hash of the exact name.
std::string folder_name(std::string_view name) {
    std::uint64_t hash = 0xcbf29ce484222325ull;
    for (const char c : name) {
        hash = (hash ^ static_cast<std::uint64_t>(static_cast<unsigned char>(c))) * 0x100000001b3ull;
    }
    std::string readable = file_name(name);
    if (readable.size() > kReadable) {
        readable.resize(kReadable);
    }
    char tail[24]{};
    (void)std::snprintf(tail, sizeof(tail), "~%016llx", static_cast<unsigned long long>(hash));
    return readable + tail;
}

// The container names the public API documents.
bool valid_container(std::string_view name) noexcept {
    if (name.size() > kMaxContainerName) {
        return false;
    }
    const std::size_t slash = name.rfind('/');
    const std::string_view path = slash == std::string_view::npos ? std::string_view{} : name.substr(0, slash);
    const std::string_view file = slash == std::string_view::npos ? name : name.substr(slash + 1u);
    for (const char c : path) {
        if (!ascii_alnum(c) && c != '_' && c != '/') {
            return false;
        }
    }
    if (file.empty() || file.back() == '.' || file.find("..") != std::string_view::npos) {
        return false;
    }
    for (const char c : file) {
        if (!ascii_alnum(c) && c != '_' && c != '.' && c != '-') {
            return false;
        }
    }
    return true;
}

// A NUL-terminated string of the guest, at most `max` bytes; false for null, over-long or unreadable.
bool guest_text(const char* p, std::size_t max, std::string* out) {
    if (p == nullptr) {
        return false;
    }
    const void* const nul = std::memchr(p, 0, max + 1u);
    if (nul == nullptr) {
        return false;
    }
    out->assign(p, static_cast<const char*>(nul));
    return true;
}

// ---- host files --------------------------------------------------------------------------------------

DWORD code_of(const std::error_code& ec) noexcept {
    return ec.category() == std::system_category() && ec.value() != 0 ? static_cast<DWORD>(ec.value()) : ERROR_GEN_FAILURE;
}

bool is_missing(DWORD code) noexcept {
    return code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND;
}

HRESULT hr_of(DWORD code) noexcept {
    return code == ERROR_DISK_FULL || code == ERROR_HANDLE_DISK_FULL ? kOutOfLocalStorage : kNoAccess;
}

DWORD read_file(const fs::path& path, std::vector<std::uint8_t>* out) {
    HANDLE h = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return ::GetLastError();
    }
    LARGE_INTEGER size{};
    DWORD err = 0;
    if (::GetFileSizeEx(h, &size) == 0) {
        err = ::GetLastError();
    } else if (size.QuadPart < 0 || static_cast<std::uint64_t>(size.QuadPart) > (1ull << 30)) {
        err = ERROR_INVALID_DATA;
    } else {
        out->assign(static_cast<std::size_t>(size.QuadPart), 0u);
        std::size_t done = 0;
        while (done < out->size()) {
            DWORD got = 0;
            const DWORD want = static_cast<DWORD>(std::min<std::size_t>(out->size() - done, 1u << 24));
            if (::ReadFile(h, out->data() + done, want, &got, nullptr) == 0) {
                err = ::GetLastError();
                break;
            }
            if (got == 0u) {
                err = ERROR_HANDLE_EOF;
                break;
            }
            done += got;
        }
    }
    ::CloseHandle(h);
    return err;
}

// A new file, written and flushed to disk (an existing one is an error: nothing is overwritten).
DWORD write_file(const fs::path& path, const std::uint8_t* data, std::size_t size) {
    HANDLE h = ::CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return ::GetLastError();
    }
    DWORD err = 0;
    std::size_t done = 0;
    while (done < size) {
        DWORD put = 0;
        const DWORD want = static_cast<DWORD>(std::min<std::size_t>(size - done, 1u << 24));
        if (::WriteFile(h, data + done, want, &put, nullptr) == 0 || put == 0u) {
            err = ::GetLastError();
            if (err == 0u) {
                err = ERROR_WRITE_FAULT;
            }
            break;
        }
        done += put;
    }
    if (err == 0u && ::FlushFileBuffers(h) == 0) {
        err = ::GetLastError();
    }
    ::CloseHandle(h);
    return err;
}

// What a version's file or folder was last written (seconds since 1970), 0 if it does not say.
std::int64_t modified_seconds(const fs::path& path) noexcept {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (::GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data) == 0) {
        return 0;
    }
    ULARGE_INTEGER t{};
    t.LowPart = data.ftLastWriteTime.dwLowDateTime;
    t.HighPart = data.ftLastWriteTime.dwHighDateTime;
    constexpr std::uint64_t kEpoch = 116444736000000000ull;  // 1601 to 1970, in 100 ns
    return t.QuadPart > kEpoch ? static_cast<std::int64_t>((t.QuadPart - kEpoch) / 10000000ull) : 0;
}

// What the host disk under `dir` allows now; the maximum if the disk does not say.
std::uint64_t disk_free(const fs::path& dir) noexcept {
    ULARGE_INTEGER free_to_caller{};
    if (::GetDiskFreeSpaceExW(dir.c_str(), &free_to_caller, nullptr, nullptr) != 0) {
        return free_to_caller.QuadPart;
    }
    return ~0ull;
}

// ---- versions ----------------------------------------------------------------------------------------

// A committed version of a container.
struct Version {
    fs::path dir;
    std::uint64_t highest{0};  // the highest version number in the container's folder, readable or not
    std::string name;
    std::string display;
    std::vector<std::string> blobs;  // blob i is the file i

    [[nodiscard]] fs::path blob(std::size_t i) const { return dir / std::to_wstring(i); }

    [[nodiscard]] std::vector<std::pair<std::string, std::uint64_t>> sizes() const {
        std::vector<std::pair<std::string, std::uint64_t>> out;
        for (std::size_t i = 0; i < blobs.size(); ++i) {
            std::error_code ec;
            const std::uintmax_t size = fs::file_size(blob(i), ec);
            out.emplace_back(blobs[i], ec ? 0u : static_cast<std::uint64_t>(size));
        }
        return out;
    }
};

void put_u32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    }
}

// The manifest: length-prefixed strings (u32 little endian): container name, display name, each blob name.
std::vector<std::uint8_t> build_manifest(const std::string& name, const std::string& display, const std::vector<std::string>& blobs) {
    std::vector<std::uint8_t> out;
    auto add = [&out](const std::string& s) {
        put_u32(out, static_cast<std::uint32_t>(s.size()));
        out.insert(out.end(), s.begin(), s.end());
    };
    add(name);
    add(display);
    for (const std::string& b : blobs) {
        add(b);
    }
    return out;
}

bool parse_manifest(const std::vector<std::uint8_t>& bytes, std::vector<std::string>* out) {
    std::size_t at = 0;
    while (at < bytes.size()) {
        if (bytes.size() - at < 4u) {
            return false;
        }
        std::uint32_t len = 0;
        for (int i = 0; i < 4; ++i) {
            len |= static_cast<std::uint32_t>(bytes[at + static_cast<std::size_t>(i)]) << (8 * i);
        }
        at += 4u;
        if (bytes.size() - at < len) {
            return false;
        }
        out->emplace_back(reinterpret_cast<const char*>(bytes.data()) + at, len);
        at += len;
    }
    return out->size() >= 2u;
}

// The number of a version folder exactly as commit names it (v1, v2, ...); 0 for anything else.
std::uint64_t version_number(const std::wstring& file) noexcept {
    if (file.size() < 2u || file.size() > 20u || file[0] != L'v' || file[1] == L'0') {
        return 0u;
    }
    std::uint64_t n = 0;
    for (std::size_t i = 1; i < file.size(); ++i) {
        if (file[i] < L'0' || file[i] > L'9') {
            return 0u;
        }
        n = n * 10u + static_cast<std::uint64_t>(file[i] - L'0');
    }
    return n;
}

bool ends_with(const std::wstring& s, std::wstring_view tail) noexcept {
    return s.size() >= tail.size() && std::wstring_view{s}.substr(s.size() - tail.size()) == tail;
}

enum class Loaded { Ok, Missing, Bad };

// The names in version folder `dir`; Bad if its manifest does not parse, a Win32 error if it cannot be read.
Loaded load(const fs::path& dir, Version* v, DWORD* err) {
    std::vector<std::uint8_t> bytes;
    const DWORD e = read_file(dir / kManifest, &bytes);
    if (e != 0u) {
        if (is_missing(e)) {
            return Loaded::Missing;
        }
        *err = e;
        return Loaded::Bad;
    }
    std::vector<std::string> names;
    if (!parse_manifest(bytes, &names)) {
        return Loaded::Bad;
    }
    v->dir = dir;
    v->name = std::move(names[0]);
    v->display = std::move(names[1]);
    v->blobs.assign(std::make_move_iterator(names.begin() + 2), std::make_move_iterator(names.end()));
    return Loaded::Ok;
}

// The container's newest readable committed version, if any (*out stays empty otherwise). Removes what
// a crash left, as far as it can: unfinished versions, and versions older than that one (a leftover
// that cannot be removed now does not make the container unreadable; the next submit, which needs the
// folder of its own version free, fails instead). An unreadable newer folder (a
// stray, or a broken manifest) is neither taken nor removed, and never costs the version below it.
// 0, or the Win32 error (ERROR_INVALID_DATA: versions exist but none reads - all are kept).
DWORD current(const fs::path& dir, std::optional<Version>* out) {
    out->reset();
    std::error_code ec;
    fs::directory_iterator it{dir, ec};
    if (ec) {
        return code_of(ec);
    }
    std::vector<std::uint64_t> committed;
    std::uint64_t highest = 0;
    for (const fs::directory_iterator end; it != end; it.increment(ec)) {
        if (ec) {
            break;
        }
        const std::wstring file = it->path().filename().wstring();
        if (ends_with(file, L".new")) {
            std::error_code rm;
            fs::remove_all(it->path(), rm);  // best effort: what cannot be removed now stays for later
        } else if (const std::uint64_t n = version_number(file); n != 0u) {
            highest = std::max(highest, n);
            std::error_code dir_ec;
            if (it->is_directory(dir_ec)) {
                committed.push_back(n);
            }
        }
    }
    if (ec) {
        return code_of(ec);
    }
    std::sort(committed.begin(), committed.end(), [](std::uint64_t a, std::uint64_t b) { return a > b; });
    DWORD err = 0;
    for (std::size_t at = 0; at < committed.size(); ++at) {
        Version v;
        const Loaded l = load(dir / (L"v" + std::to_wstring(committed[at])), &v, &err);
        if (l == Loaded::Ok) {
            for (std::size_t old = at + 1u; old < committed.size(); ++old) {
                std::error_code rm;
                fs::remove_all(dir / (L"v" + std::to_wstring(committed[old])), rm);  // best effort, as above
            }
            v.highest = highest;
            *out = std::move(v);
            return 0u;
        }
        if (err != 0u) {
            return err;
        }
    }
    return committed.empty() ? 0u : ERROR_INVALID_DATA;
}

// The version of container `name` in `dir`; none for a missing container or another name that hashes alike.
DWORD current_named(const fs::path& dir, const std::string& name, std::optional<Version>* out) {
    DWORD e = current(dir, out);
    if (is_missing(e)) {
        out->reset();
        return 0u;
    }
    if (e == 0u && out->has_value() && (*out)->name != name) {
        out->reset();
    }
    return e;
}

fs::path container_dir(const fs::path& root, const std::string& name) {
    return root / std::filesystem::path{folder_name(name)};
}

// A blob of a new version: new data, or the previous version's file.
struct Source {
    const std::vector<std::uint8_t>* data{nullptr};  // null: `kept`
    fs::path kept;
};

// Writes version `number` of the container in `dir` and commits it with one directory rename.
DWORD commit(const fs::path& dir, std::uint64_t number, const std::string& name, const std::string& display,
             const std::vector<std::pair<std::string, Source>>& blobs) {
    const fs::path staged = dir / (L"v" + std::to_wstring(number) + L".new");
    std::error_code ec;
    fs::remove_all(staged, ec);
    if (ec) {
        return code_of(ec);
    }
    fs::create_directories(staged, ec);
    if (ec) {
        return code_of(ec);
    }
    std::vector<std::string> names;
    for (std::size_t i = 0; i < blobs.size(); ++i) {
        const fs::path path = staged / std::to_wstring(i);
        const Source& s = blobs[i].second;
        DWORD e = 0;
        if (s.data != nullptr) {
            e = write_file(path, s.data->data(), s.data->size());
        } else {
            // Files are never changed in place, so sharing one is safe; a volume without hard links copies.
            fs::create_hard_link(s.kept, path, ec);
            if (ec) {
                std::vector<std::uint8_t> bytes;
                e = read_file(s.kept, &bytes);
                if (e == 0u) {
                    e = write_file(path, bytes.data(), bytes.size());
                }
            }
        }
        if (e != 0u) {
            return e;
        }
        names.push_back(blobs[i].first);
    }
    const std::vector<std::uint8_t> manifest = build_manifest(name, display, names);
    DWORD e = write_file(staged / kManifest, manifest.data(), manifest.size());
    if (e != 0u) {
        return e;
    }
    const fs::path final_dir = dir / (L"v" + std::to_wstring(number));
    for (int attempt = 0; attempt < 5; ++attempt) {
        fs::rename(staged, final_dir, ec);  // the commit; a scanner may hold the folder for a moment
        if (!ec) {
            return 0u;
        }
        ::Sleep(20u);
    }
    return code_of(ec);
}

// The containers under a provider's root by exact name (name, folder), folder names checked against
// their name's own.
std::vector<std::pair<std::string, fs::path>> list_containers(const fs::path& root) {
    std::vector<std::pair<std::string, fs::path>> out;
    std::error_code ec;
    fs::directory_iterator it{root, ec};
    for (const fs::directory_iterator end; !ec && it != end; it.increment(ec)) {
        std::error_code dir_ec;
        if (!it->is_directory(dir_ec)) {
            continue;
        }
        const std::wstring file = it->path().filename().wstring();
        if (ends_with(file, L".gone")) {
            std::error_code rm;
            fs::remove_all(it->path(), rm);
        } else if (file.find(L'~') != std::wstring::npos) {
            std::optional<Version> v;
            if (current(it->path(), &v) == 0u && v.has_value() && container_dir(root, v->name).filename() == it->path().filename()) {
                out.emplace_back(v->name, it->path());
            }
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::uint64_t used_bytes(const fs::path& root) {
    std::uint64_t sum = 0;
    for (const auto& [name, dir] : list_containers(root)) {
        std::optional<Version> v;
        if (current_named(dir, name, &v) == 0u && v.has_value()) {
            for (const auto& [blob, size] : v->sizes()) {
                sum += size;
            }
        }
    }
    return sum;
}

// Quota left under a provider's root, or less if the host disk is fuller.
std::uint64_t remaining(const fs::path& root) {
    const std::uint64_t used = used_bytes(root);
    return std::min(kQuota > used ? kQuota - used : 0u, disk_free(root));
}

// Why an update writing `written` bytes, `replaced` of them over blobs it replaces, does not fit: past
// the per-user quota (`used` bytes kept), or past the host disk's `free` bytes (the new version is
// written before the old one goes, so nothing it replaces counts there).
HRESULT no_room(std::uint64_t written, std::uint64_t replaced, std::uint64_t used, std::uint64_t free_bytes) noexcept {
    if (written > (kQuota > used ? kQuota - used : 0u) + replaced) {
        return kQuotaExceeded;
    }
    if (written > free_bytes) {
        return kOutOfLocalStorage;
    }
    return S_OK;
}

// ---- operations --------------------------------------------------------------------------------------

// Applies `u` as one new version of its container.
HRESULT submit_update(State& st, const State::Update& u) {
    std::lock_guard lk{st.saves_mu};
    std::optional<Version> cur;
    const DWORD e = current(u.dir, &cur);
    if (e != 0u && !is_missing(e)) {
        return hr_of(e);
    }
    if (cur.has_value() && cur->name != u.name) {
        return kNoAccess;  // another container's name hashes alike: never mix the two
    }
    // The blobs after the update: name -> new data or the kept file.
    std::map<std::string, Source> blobs;
    std::uint64_t replaced = 0;
    if (cur.has_value()) {
        const auto sizes = cur->sizes();
        for (std::size_t i = 0; i < cur->blobs.size(); ++i) {
            blobs[cur->blobs[i]] = Source{nullptr, cur->blob(i)};
            if (u.changes.count(cur->blobs[i]) != 0u) {
                replaced += sizes[i].second;
            }
        }
    }
    for (const auto& [name, data] : u.changes) {
        blobs.erase(name);
        if (data.has_value()) {
            blobs[name] = Source{&*data, {}};
        }
    }
    if (u.pending > kMaxUpdate) {
        return kUpdateTooBig;
    }
    const fs::path root = u.dir.parent_path();
    const HRESULT room = no_room(u.pending, replaced, used_bytes(root), disk_free(root));
    if (room < 0) {
        return room;
    }
    const std::string display = u.display.has_value() ? *u.display : (cur.has_value() ? cur->display : std::string{});
    const std::uint64_t number = cur.has_value() ? cur->highest + 1u : 1u;
    std::vector<std::pair<std::string, Source>> ordered(blobs.begin(), blobs.end());
    const DWORD c = commit(u.dir, number, u.name, display, ordered);
    if (c != 0u) {
        return hr_of(c);
    }
    // The old version is garbage now; a crash here leaves it for later.
    if (cur.has_value()) {
        std::error_code rm;
        fs::remove_all(cur->dir, rm);
    }
    return S_OK;
}

// Deletes a container: renamed away in one step, then removed. A container that is not there is gone.
HRESULT delete_container(State& st, const fs::path& root, const std::string& name) {
    std::lock_guard lk{st.saves_mu};
    const fs::path dir = container_dir(root, name);
    std::optional<Version> cur;
    const DWORD e = current_named(dir, name, &cur);
    if (e != 0u) {
        return hr_of(e);
    }
    if (!cur.has_value()) {
        return S_OK;
    }
    fs::path gone = dir;
    gone += L".gone";
    std::error_code ec;
    fs::remove_all(gone, ec);
    fs::rename(dir, gone, ec);
    if (ec) {
        return hr_of(code_of(ec));
    }
    fs::remove_all(gone, ec);
    return S_OK;
}

// The named blobs (all of them for an empty `names` and `all`) of a container with their data.
HRESULT read_blobs(State& st, const State::Container& c, bool all, const std::vector<std::string>& names,
                   std::vector<std::pair<std::string, std::vector<std::uint8_t>>>* out) {
    std::lock_guard lk{st.saves_mu};
    std::optional<Version> v;
    const DWORD e = current_named(c.dir, c.name, &v);
    if (e != 0u) {
        return hr_of(e);
    }
    if (!v.has_value()) {
        return kBlobNotFound;
    }
    const std::vector<std::string>& wanted = all ? v->blobs : names;
    for (const std::string& name : wanted) {
        const auto at = std::find(v->blobs.begin(), v->blobs.end(), name);
        if (at == v->blobs.end()) {
            return kBlobNotFound;
        }
        std::vector<std::uint8_t> data;
        const DWORD r = read_file(v->blob(static_cast<std::size_t>(at - v->blobs.begin())), &data);
        if (r != 0u) {
            return hr_of(r);
        }
        out->emplace_back(name, std::move(data));
    }
    return S_OK;
}

// ---- the guest's structures --------------------------------------------------------------------------

// One blob as the public API lays it out: name pointer, size, data pointer.
constexpr std::size_t kBlobBytes = 24u;

// Blobs laid out as the title reads them: the blob array, then each name (NUL-terminated) and its data,
// with pointers `base` plus offset.
std::vector<std::uint8_t> layout(const std::vector<std::pair<std::string, std::vector<std::uint8_t>>>& blobs, std::uint64_t base) {
    std::vector<std::uint8_t> out(blobs.size() * kBlobBytes, 0u);
    for (std::size_t i = 0; i < blobs.size(); ++i) {
        const std::uint64_t name_at = base + out.size();
        out.insert(out.end(), blobs[i].first.begin(), blobs[i].first.end());
        out.push_back(0u);
        const std::uint64_t data_at = base + out.size();
        out.insert(out.end(), blobs[i].second.begin(), blobs[i].second.end());
        const std::uint32_t size = static_cast<std::uint32_t>(blobs[i].second.size());
        std::memcpy(out.data() + i * kBlobBytes, &name_at, 8u);
        std::memcpy(out.data() + i * kBlobBytes + 8u, &size, 4u);
        std::memcpy(out.data() + i * kBlobBytes + 16u, &data_at, 8u);
    }
    return out;
}

struct ContainerInfo {
    const char* name;
    const char* display_name;
    std::uint32_t blob_count;
    std::uint64_t total_size;
    std::int64_t last_modified;
    bool needs_sync;
};
static_assert(sizeof(ContainerInfo) == 48);

struct BlobInfo {
    const char* name;
    std::uint32_t size;
};
static_assert(sizeof(BlobInfo) == 16);

using ContainerCallback = unsigned char(WINAPI*)(const ContainerInfo*, void*);
using BlobCallback = unsigned char(WINAPI*)(const BlobInfo*, void*);

struct ContainerReport {
    std::string name;
    std::string display;
    std::uint32_t blob_count;
    std::uint64_t total_size;
    std::int64_t last_modified;
};

// ---- handles -----------------------------------------------------------------------------------------

bool is_user(const void* handle) noexcept {
    ConsoleServices::Impl* const im = active();
    return im != nullptr && handle != nullptr && handle == static_cast<const void*>(im->user_handle.data());
}

bool find_provider(State& st, const void* h, fs::path* root) {
    std::lock_guard lk{st.handles_mu};
    const auto it = st.providers.find(h);
    if (it == st.providers.end()) {
        return false;
    }
    *root = it->second->root;
    return true;
}

bool find_container(State& st, const void* h, State::Container* out) {
    std::lock_guard lk{st.handles_mu};
    const auto it = st.containers.find(h);
    if (it == st.containers.end()) {
        return false;
    }
    *out = *it->second;
    return true;
}

template <typename T>
void erase_handle(std::map<const void*, std::unique_ptr<T>>& table, std::mutex& mu, const void* h) noexcept {
    try {
        std::lock_guard lk{mu};
        table.erase(h);
    } catch (...) {
    }
}

// Opens the provider of the one user for `config`: its folder under <data root>/<title id>/saves.
HRESULT open_provider(ConsoleServices::Impl* im, State& st, const std::string& config, const void** handle) {
    fs::path saves;
    switch (title_folder(im, "saves", false, &saves)) {
        case TitleFolder::Ready:
            break;
        case TitleFolder::InsidePackage:
            gap(im, "game save: the data root lies inside the package; saves refused");
            return kNoAccess;
        default:
            return kNoAccess;  // no data root (nothing is created), or it cannot be resolved
    }
    char xuid[24]{};
    (void)std::snprintf(xuid, sizeof(xuid), "%016llX", static_cast<unsigned long long>(kXuid));
    const fs::path root = saves / xuid / fs::path{folder_name(config)};
    // The provider's folder lies under the saves folder whatever is already on disk: a link planted in
    // the way is refused before anything is created through it.
    std::error_code ec;
    const fs::path resolved = fs::weakly_canonical(root, ec);
    const fs::path resolved_saves = fs::weakly_canonical(saves, ec);
    if (ec || !path_inside(resolved, resolved_saves)) {
        return kNoAccess;
    }
    fs::create_directories(root, ec);
    if (ec || !fs::is_directory(root, ec)) {
        return kNoAccess;
    }
    auto provider = std::make_unique<State::Provider>();
    provider->root = root;
    const void* const h = provider.get();
    {
        std::lock_guard lk{st.handles_mu};
        st.providers.emplace(h, std::move(provider));
    }
    *handle = h;
    return S_OK;
}

// The containers of `root` that `keep` accepts, in name order, read under the files' lock.
std::vector<ContainerReport> collect_containers(State& st, const fs::path& root, const std::string* only) {
    std::vector<ContainerReport> out;
    std::lock_guard lk{st.saves_mu};
    auto add = [&out](const std::string& name, const fs::path& dir) {
        std::optional<Version> v;
        if (current_named(dir, name, &v) != 0u || !v.has_value()) {
            return;
        }
        std::uint64_t total = 0;
        for (const auto& [blob, size] : v->sizes()) {
            total += size;
        }
        out.push_back({v->name, v->display, static_cast<std::uint32_t>(v->blobs.size()), total, modified_seconds(v->dir / kManifest)});
    };
    if (only != nullptr) {
        add(*only, container_dir(root, *only));
    } else {
        for (const auto& [name, dir] : list_containers(root)) {
            add(name, dir);
        }
    }
    return out;
}

// Calls `callback` with each container until it returns false; never under a lock (it may call back).
void report_containers(const std::vector<ContainerReport>& reports, void* context, ContainerCallback callback) {
    for (const ContainerReport& r : reports) {
        const ContainerInfo info{r.name.c_str(), r.display.c_str(), r.blob_count, r.total_size, r.last_modified, false};
        if (callback(&info, context) == 0u) {
            break;
        }
    }
}

// ---- the table ---------------------------------------------------------------------------------------

HRESULT WINAPI save_query_interface(void* self, const GUID* iid, void** out) noexcept {
    std::size_t n = 0;
    const GUID* const* known = game_save_iids(&n);
    return query_interface_impl(self, iid, out, known, n);
}

// 0x20 XGameSaveInitializeProviderAsync(user, configuration id (may be null), sync on demand, block):
// the one user, a provider folder for the configuration; offline there is nothing to sync.
HRESULT WINAPI save_initialize_async(void* /*self*/, const void* user, const char* config, unsigned char /*sync_on_demand*/,
                                     void* block) noexcept {
    ConsoleServices::Impl* const im = active();
    State* const st = state();
    if (im == nullptr || st == nullptr) {
        return kEUnexpected;
    }
    HRESULT hr = kEFail;
    const void* handle = nullptr;
    try {
        std::string name = "default";
        if (!is_user(user)) {
            hr = kEInvalidArg;
        } else if (config != nullptr && !guest_text(config, kMaxText, &name)) {
            hr = kEInvalidArg;
        } else {
            if (name.empty()) {
                name = "default";  // an empty id names no configuration, like none
            }
            hr = open_provider(im, *st, name, &handle);
        }
    } catch (...) {
        hr = kEFail;
    }
    return async_finished(block, &g_init_identity, hr, hr >= 0 ? &handle : nullptr, sizeof(handle));
}

// 0x28 XGameSaveInitializeProviderResult(block, out provider)
HRESULT WINAPI save_initialize_result(void* /*self*/, void* block, const void** out) noexcept {
    if (out == nullptr) {
        return kEInvalidArg;
    }
    return async_get_result(block, &g_init_identity, sizeof(*out), out, nullptr);
}

// 0x30 XGameSaveCloseProvider(provider): returns nothing.
void WINAPI save_close_provider(void* /*self*/, const void* provider) noexcept {
    if (State* const st = state(); st != nullptr) {
        erase_handle(st->providers, st->handles_mu, provider);
    }
}

// 0x40 XGameSaveGetRemainingQuotaAsync(provider, block)
HRESULT WINAPI save_quota_async(void* /*self*/, const void* provider, void* block) noexcept {
    State* const st = state();
    if (st == nullptr) {
        return kEUnexpected;
    }
    HRESULT hr = kEFail;
    std::int64_t left = 0;
    try {
        fs::path root;
        if (!find_provider(*st, provider, &root)) {
            hr = kEInvalidArg;
        } else {
            std::lock_guard lk{st->saves_mu};
            left = static_cast<std::int64_t>(remaining(root));
            hr = S_OK;
        }
    } catch (...) {
        hr = kEFail;
    }
    return async_finished(block, &g_quota_identity, hr, hr >= 0 ? &left : nullptr, sizeof(left));
}

// 0x48 XGameSaveGetRemainingQuotaResult(block, out bytes)
HRESULT WINAPI save_quota_result(void* /*self*/, void* block, std::int64_t* out) noexcept {
    if (out == nullptr) {
        return kEInvalidArg;
    }
    return async_get_result(block, &g_quota_identity, sizeof(*out), out, nullptr);
}

// 0x58 XGameSaveDeleteContainerAsync(provider, name, block)
HRESULT WINAPI save_delete_async(void* /*self*/, const void* provider, const char* name, void* block) noexcept {
    State* const st = state();
    if (st == nullptr) {
        return kEUnexpected;
    }
    HRESULT hr = kEFail;
    try {
        fs::path root;
        std::string container;
        if (!find_provider(*st, provider, &root) || !guest_text(name, kMaxText, &container)) {
            hr = kEInvalidArg;
        } else if (!valid_container(container)) {
            hr = kInvalidContainerName;
        } else {
            hr = delete_container(*st, root, container);
        }
    } catch (...) {
        hr = kEFail;
    }
    return async_finished(block, &g_delete_identity, hr, nullptr, 0u);
}

// 0x60 XGameSaveDeleteContainerResult(block)
HRESULT WINAPI save_delete_result(void* /*self*/, void* block) noexcept {
    return async_get_result(block, &g_delete_identity, 0u, nullptr, nullptr);
}

// 0x68 XGameSaveGetContainerInfo(provider, name, context, callback): reports the container if it
// exists; a missing one is no error, the callback just does not run.
HRESULT WINAPI save_container_info(void* /*self*/, const void* provider, const char* name, void* context,
                                   ContainerCallback callback) noexcept {
    State* const st = state();
    if (st == nullptr) {
        return kEUnexpected;
    }
    try {
        fs::path root;
        std::string container;
        if (!find_provider(*st, provider, &root) || !guest_text(name, kMaxText, &container) || callback == nullptr) {
            return kEInvalidArg;
        }
        if (!valid_container(container)) {
            return kInvalidContainerName;
        }
        report_containers(collect_containers(*st, root, &container), context, callback);
        return S_OK;
    } catch (...) {
        return kEFail;
    }
}

// 0x70 XGameSaveEnumerateContainerInfo(provider, context, callback)
HRESULT WINAPI save_enumerate_containers(void* /*self*/, const void* provider, void* context, ContainerCallback callback) noexcept {
    State* const st = state();
    if (st == nullptr) {
        return kEUnexpected;
    }
    try {
        fs::path root;
        if (!find_provider(*st, provider, &root) || callback == nullptr) {
            return kEInvalidArg;
        }
        report_containers(collect_containers(*st, root, nullptr), context, callback);
        return S_OK;
    } catch (...) {
        return kEFail;
    }
}

// 0x80 XGameSaveCreateContainer(provider, name, out container): the container exists once an update
// to it is submitted; nothing is written here.
HRESULT WINAPI save_create_container(void* /*self*/, const void* provider, const char* name, const void** out) noexcept {
    State* const st = state();
    if (st == nullptr) {
        return kEUnexpected;
    }
    try {
        fs::path root;
        std::string container;
        if (!find_provider(*st, provider, &root) || !guest_text(name, kMaxText, &container) || out == nullptr) {
            return kEInvalidArg;
        }
        if (!valid_container(container)) {
            return kInvalidContainerName;
        }
        auto c = std::make_unique<State::Container>();
        c->name = container;
        c->dir = container_dir(root, container);
        const void* const h = c.get();
        {
            std::lock_guard lk{st->handles_mu};
            st->containers.emplace(h, std::move(c));
        }
        *out = h;
        return S_OK;
    } catch (...) {
        return kEFail;
    }
}

// 0x88 XGameSaveCloseContainer(container): returns nothing.
void WINAPI save_close_container(void* /*self*/, const void* container) noexcept {
    if (State* const st = state(); st != nullptr) {
        erase_handle(st->containers, st->handles_mu, container);
    }
}

// 0x98 XGameSaveEnumerateBlobInfoByName(container, prefix, context, callback): a container that is
// not there has no blobs.
HRESULT WINAPI save_enumerate_blobs(void* /*self*/, const void* container, const char* prefix, void* context,
                                    BlobCallback callback) noexcept {
    State* const st = state();
    if (st == nullptr) {
        return kEUnexpected;
    }
    try {
        State::Container c;
        if (!find_container(*st, container, &c) || callback == nullptr) {
            return kEInvalidArg;
        }
        std::string wanted;
        if (prefix != nullptr && !guest_text(prefix, kMaxText, &wanted)) {
            return kEInvalidArg;
        }
        std::vector<std::pair<std::string, std::uint64_t>> blobs;
        {
            std::lock_guard lk{st->saves_mu};
            std::optional<Version> v;
            const DWORD e = current_named(c.dir, c.name, &v);
            if (e != 0u) {
                return hr_of(e);
            }
            if (v.has_value()) {
                blobs = v->sizes();
            }
        }
        for (const auto& [name, size] : blobs) {
            if (name.compare(0, wanted.size(), wanted) != 0) {
                continue;
            }
            const BlobInfo info{name.c_str(), static_cast<std::uint32_t>(size)};
            if (callback(&info, context) == 0u) {
                break;
            }
        }
        return S_OK;
    } catch (...) {
        return kEFail;
    }
}

// The names a title passes: `count` strings, or every blob if the list is null. False: unreadable.
bool guest_names(const char* const* names, std::size_t count, std::vector<std::string>* out) {
    if (count > kMaxNamesPerCall) {
        return false;
    }
    for (std::size_t i = 0; i < count; ++i) {
        std::string s;
        if (!guest_text(names[i], kMaxText, &s)) {
            return false;
        }
        out->push_back(std::move(s));
    }
    return true;
}

// 0xa0 XGameSaveReadBlobData(container, names (null: all), in/out count, buffer size, buffer): the
// buffer gets the blob array, then each name and its data, pointers into the buffer.
HRESULT WINAPI save_read_blobs(void* /*self*/, const void* container, const char* const* names, std::uint32_t* count,
                               std::size_t size, std::uint8_t* out) noexcept {
    State* const st = state();
    if (st == nullptr) {
        return kEUnexpected;
    }
    try {
        State::Container c;
        if (!find_container(*st, container, &c) || count == nullptr) {
            return kEInvalidArg;
        }
        std::vector<std::string> wanted;
        if (names != nullptr && !guest_names(names, *count, &wanted)) {
            return kEInvalidArg;
        }
        std::vector<std::pair<std::string, std::vector<std::uint8_t>>> blobs;
        const HRESULT hr = read_blobs(*st, c, names == nullptr, wanted, &blobs);
        if (hr < 0) {
            return hr;
        }
        const std::vector<std::uint8_t> bytes = layout(blobs, reinterpret_cast<std::uintptr_t>(out));
        if (out == nullptr || size < bytes.size()) {
            return kBufferTooSmall;
        }
        std::memcpy(out, bytes.data(), bytes.size());
        *count = static_cast<std::uint32_t>(blobs.size());
        return S_OK;
    } catch (...) {
        return kEFail;
    }
}

// 0xa8 XGameSaveReadBlobDataAsync(container, names (null: all), count, block): read at once; the result
// holds the layout with pointers relative to the title's buffer, fixed up when the title takes it.
HRESULT WINAPI save_read_async(void* /*self*/, const void* container, const char* const* names, std::uint32_t count,
                               void* block) noexcept {
    State* const st = state();
    if (st == nullptr) {
        return kEUnexpected;
    }
    HRESULT hr = kEFail;
    std::vector<std::uint8_t> bytes;
    try {
        State::Container c;
        std::vector<std::string> wanted;
        if (!find_container(*st, container, &c) || (names != nullptr && !guest_names(names, count, &wanted))) {
            hr = kEInvalidArg;
        } else {
            std::vector<std::pair<std::string, std::vector<std::uint8_t>>> blobs;
            hr = read_blobs(*st, c, names == nullptr, wanted, &blobs);
            if (hr >= 0) {
                bytes = layout(blobs, 0u);
            }
        }
    } catch (...) {
        hr = kEFail;
    }
    return async_finished(block, &g_read_identity, hr, hr >= 0 ? bytes.data() : nullptr, hr >= 0 ? bytes.size() : 0u);
}

// 0xb0 XGameSaveReadBlobDataResult(block, buffer size, buffer, out count): a buffer too small gets the
// documented error and the result stays for a retry with a larger one.
HRESULT WINAPI save_read_result(void* /*self*/, void* block, std::size_t size, std::uint8_t* out, std::uint32_t* count) noexcept {
    std::size_t used = 0;
    const HRESULT hr = async_get_result(block, &g_read_identity, size, out, &used);
    if (hr == kENotSufficientBuffer) {
        return kBufferTooSmall;
    }
    if (hr < 0) {
        return hr;
    }
    // The first name follows the blob array, so its offset gives the count.
    std::size_t blobs = 0;
    if (used >= kBlobBytes) {
        std::uint64_t first = 0;
        std::memcpy(&first, out, 8u);
        blobs = static_cast<std::size_t>(first / kBlobBytes);
        if (blobs * kBlobBytes > used) {
            return kEFail;
        }
    }
    for (std::size_t i = 0; i < blobs; ++i) {
        for (const std::size_t field : {std::size_t{0}, std::size_t{16}}) {
            std::uint64_t p = 0;
            std::memcpy(&p, out + i * kBlobBytes + field, 8u);
            p += reinterpret_cast<std::uintptr_t>(out);
            std::memcpy(out + i * kBlobBytes + field, &p, 8u);
        }
    }
    if (count == nullptr) {
        return kEInvalidArg;
    }
    *count = static_cast<std::uint32_t>(blobs);
    return S_OK;
}

// 0xb8 XGameSaveCreateUpdate(container, display name (may be null), out update)
HRESULT WINAPI save_create_update(void* /*self*/, const void* container, const char* display, const void** out) noexcept {
    State* const st = state();
    if (st == nullptr) {
        return kEUnexpected;
    }
    try {
        State::Container c;
        if (!find_container(*st, container, &c) || out == nullptr) {
            return kEInvalidArg;
        }
        auto u = std::make_unique<State::Update>();
        u->name = c.name;
        u->dir = c.dir;
        if (display != nullptr) {
            std::string text;
            if (!guest_text(display, kMaxText, &text)) {
                return kEInvalidArg;
            }
            u->display = std::move(text);
        }
        const void* const h = u.get();
        {
            std::lock_guard lk{st->handles_mu};
            st->updates.emplace(h, std::move(u));
        }
        *out = h;
        return S_OK;
    } catch (...) {
        return kEFail;
    }
}

// 0xc0 XGameSaveCloseUpdate(update): returns nothing; an update never submitted leaves nothing.
void WINAPI save_close_update(void* /*self*/, const void* update) noexcept {
    if (State* const st = state(); st != nullptr) {
        erase_handle(st->updates, st->handles_mu, update);
    }
}

// 0xc8 XGameSaveSubmitBlobWrite(update, name, data, size): kept in memory until the submit.
HRESULT WINAPI save_write_blob(void* /*self*/, const void* update, const char* name, const std::uint8_t* data,
                               std::size_t size) noexcept {
    State* const st = state();
    if (st == nullptr) {
        return kEUnexpected;
    }
    try {
        std::string blob;
        if (!guest_text(name, kMaxText, &blob) || blob.empty() || (data == nullptr && size > 0u)) {
            return kEInvalidArg;
        }
        if (size > kMaxUpdate) {
            return kUpdateTooBig;
        }
        std::lock_guard lk{st->handles_mu};
        const auto it = st->updates.find(update);
        if (it == st->updates.end()) {
            return kEInvalidArg;
        }
        State::Update& u = *it->second;
        std::uint64_t without = u.pending;
        if (const auto prior = u.changes.find(blob); prior != u.changes.end() && prior->second.has_value()) {
            without -= prior->second->size();
        }
        if (without + size > kMaxUpdate) {
            return kUpdateTooBig;  // the update is left as it was
        }
        u.changes[blob] = std::vector<std::uint8_t>(data, data + size);
        u.pending = without + size;
        return S_OK;
    } catch (...) {
        return kEFail;
    }
}

// 0xd0 XGameSaveSubmitBlobDelete(update, name)
HRESULT WINAPI save_delete_blob(void* /*self*/, const void* update, const char* name) noexcept {
    State* const st = state();
    if (st == nullptr) {
        return kEUnexpected;
    }
    try {
        std::string blob;
        if (!guest_text(name, kMaxText, &blob) || blob.empty()) {
            return kEInvalidArg;
        }
        std::lock_guard lk{st->handles_mu};
        const auto it = st->updates.find(update);
        if (it == st->updates.end()) {
            return kEInvalidArg;
        }
        State::Update& u = *it->second;
        if (const auto prior = u.changes.find(blob); prior != u.changes.end() && prior->second.has_value()) {
            u.pending -= prior->second->size();
        }
        u.changes[blob] = std::nullopt;
        return S_OK;
    } catch (...) {
        return kEFail;
    }
}

// 0xe0 XGameSaveSubmitUpdateAsync(update, block): all or nothing.
HRESULT WINAPI save_submit_async(void* /*self*/, const void* update, void* block) noexcept {
    State* const st = state();
    if (st == nullptr) {
        return kEUnexpected;
    }
    HRESULT hr = kEFail;
    try {
        State::Update snapshot;
        bool found = false;
        {
            std::lock_guard lk{st->handles_mu};
            if (const auto it = st->updates.find(update); it != st->updates.end()) {
                snapshot = *it->second;
                found = true;
            }
        }
        hr = found ? submit_update(*st, snapshot) : kEInvalidArg;
    } catch (...) {
        hr = kEFail;
    }
    return async_finished(block, &g_submit_identity, hr, nullptr, 0u);
}

// 0xe8 XGameSaveSubmitUpdateResult(block)
HRESULT WINAPI save_submit_result(void* /*self*/, void* block) noexcept {
    return async_get_result(block, &g_submit_identity, 0u, nullptr, nullptr);
}

}  // namespace

const void* const* game_save_table() noexcept {
    static const std::array<const void*, kTableSlots> table = [] {
        auto t = all_missing<kAreaGameSave>();
        t[0] = slot(&save_query_interface);
        t[1] = slot(&add_ref);
        t[2] = slot(&release);
        t[4] = slot(&save_initialize_async);     // 0x20 (0x18, the blocking form, is a recorded gap)
        t[5] = slot(&save_initialize_result);    // 0x28
        t[6] = slot(&save_close_provider);       // 0x30
        t[8] = slot(&save_quota_async);          // 0x40 (0x38, blocking: a gap)
        t[9] = slot(&save_quota_result);         // 0x48
        t[11] = slot(&save_delete_async);        // 0x58 (0x50, blocking: a gap)
        t[12] = slot(&save_delete_result);       // 0x60
        t[13] = slot(&save_container_info);      // 0x68
        t[14] = slot(&save_enumerate_containers);  // 0x70 (0x78, by name prefix: a gap)
        t[16] = slot(&save_create_container);    // 0x80
        t[17] = slot(&save_close_container);     // 0x88 (0x90, all blob info: a gap)
        t[19] = slot(&save_enumerate_blobs);     // 0x98
        t[20] = slot(&save_read_blobs);          // 0xa0
        t[21] = slot(&save_read_async);          // 0xa8
        t[22] = slot(&save_read_result);         // 0xb0
        t[23] = slot(&save_create_update);       // 0xb8
        t[24] = slot(&save_close_update);        // 0xc0
        t[25] = slot(&save_write_blob);          // 0xc8
        t[26] = slot(&save_delete_blob);         // 0xd0
        t[28] = slot(&save_submit_async);        // 0xe0 (0xd8, blocking: a gap)
        t[29] = slot(&save_submit_result);       // 0xe8
        return t;
    }();
    return table.data();
}

}  // namespace detail

}  // namespace pz::abi::console_services
