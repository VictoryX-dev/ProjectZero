// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-064: targeted tests of the game-runtime service areas of the console runtime provider. A probe
// guest (tests/exec/payloads/console_services) initialises the runtime the way a title's stub does,
// asks QueryApiImpl for the task-queue, system, analytics, user, game, persistent local storage, package and
// game-save areas and calls their methods through the function tables; it checks every result itself and
// reports the first failing step through its exit code. The tests pin that code, the counters and the exact
// texts of what is not implemented, and check what the storage and game-save areas leave on disk.

#include <gtest/gtest.h>

#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "pz/abi/console_runtime.hpp"
#include "pz/abi/game_ui_host.hpp"
#include "pz/abi/guest_process.hpp"
#include "console_services.hpp"

namespace {

using namespace pz::abi;

// The number of threads of this process.
unsigned thread_count() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return 0;
    }
    unsigned n = 0;
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID == GetCurrentProcessId()) {
            ++n;
        }
    }
    CloseHandle(snap);
    return n;
}

struct Outcome {
    GuestExitStatus status{};
    ConsoleRuntimeCounters counters{};
    std::vector<std::string> gaps;
    std::vector<ConsoleApiQuery> asked;
};

namespace fs = std::filesystem;

// The probe's manifest quota (the storage steps compare with it) and what its storage folder holds.
constexpr std::uint64_t kQuota = 1048576u;  // the probe's PZ_QUOTA (1 MiB, a manifest's SizeMB 1)

// A fresh directory under the host's temporary directory that is the data root of a run; removed at the
// end of the test (it is the one place a run may write to).
class DataRoot {
public:
    DataRoot() {
        static std::atomic<unsigned> counter{0};
        path_ = fs::temp_directory_path() / ("pz_console_services_" + std::to_string(GetCurrentProcessId()) + "_" +
                                              std::to_string(counter.fetch_add(1u)));
        std::error_code ec;
        fs::remove_all(path_, ec);
        fs::create_directories(path_, ec);
    }
    ~DataRoot() {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }
    DataRoot(const DataRoot&) = delete;
    DataRoot& operator=(const DataRoot&) = delete;
    [[nodiscard]] const fs::path& path() const { return path_; }

    // The title's storage folder holding what the probe expects (125 bytes in two files).
    void prepare_title_folder(const char* title_id_text) const {
        const fs::path storage = path_ / title_id_text / "storage";
        fs::create_directories(storage / "slot");
        std::ofstream{storage / "save.dat", std::ios::binary} << std::string(100, 'a');
        std::ofstream{storage / "slot" / "x.dat", std::ios::binary} << std::string(25, 'b');
    }

private:
    fs::path path_;
};

ConsoleRuntimeConfig storage_config(const fs::path& data_root) {
    ConsoleRuntimeConfig cfg{};
    cfg.data_root = data_root;
    cfg.persistent_storage_bytes = kQuota;
    return cfg;
}

// Runs the probe guest (or its Series S build) once through `console`.
void run_probe(ConsoleRuntimeProvider& console, Outcome& out, const wchar_t* exe = L"console_services_app.exe",
               std::vector<std::wstring> arguments = {}) {
    GuestProcessConfig gc{};
    gc.host_package_root = std::filesystem::path{PZ_CONSOLE_SERVICES_PAYLOAD_DIR};
    gc.exe_relative_path = exe;
    gc.arguments = std::move(arguments);
    gc.providers = {&console};
    gc.timeout = std::chrono::seconds{60};
    auto gp = GuestProcess::create(std::move(gc));
    ASSERT_TRUE(gp.has_value()) << gp.error().message;
    auto loaded = (*gp)->load();
    ASSERT_TRUE(loaded.has_value()) << loaded.error().detail << " " << loaded.error().module << "!" << loaded.error().symbol;
    auto status = (*gp)->run();
    ASSERT_TRUE(status.has_value()) << status.error().message;
    (*gp)->teardown();
    out.status = *status;
    out.counters = console.counters();
    out.gaps = console.unimplemented_service_methods();
    out.asked = console.unimplemented_api_queries();
}

// The same with and without a usable data root: without one the storage methods answer "not supported",
// which is no gap, and with one the path methods answer the mounted drive.
void expect_pinned(const Outcome& o) {
    // 0x7001: every step of the probe passed, among them the thread-pool queue (two callbacks that only
    // finish when they run at the same time), delayed callbacks, async blocks, the serialized queue
    // (eight callbacks never overlapping, in submission order), the default and a title-set process
    // queue; the user area (async add of the one local user, handles, ids, gamertag, privileges, token
    // failure, events, devices), the game area (title id, feature checks, invites, events), persistent
    // local storage (the path of the mounted drive and a file written, counted, read back and deleted
    // through it, space against the manifest quota, the prompt for space), the networking area (the
    // offline connectivity hint, port, registrations that hand out tokens, security information and
    // certificate verification refused) and the display area (HDR disabled, a URI not launched, screen
    // timeout deferrals), the game UI area (a profile card closed at once, text entry cancelled, nothing typed) and the
    // speech synthesis area (no voices, no voice selectable, no stream), the package area
    // (identifier, monitors, availability, install, mount, enumeration) and the game-save area (a provider,
    // containers of named blobs written by updates, enumerated and read back byte for byte, replaced,
    // deleted, the quota, names that would escape, handles that are not live; without a data root
    // initialisation fails). The exit code of a failing step
    // names it (see the header of console_services_app.c).
    EXPECT_EQ(o.status.reason, GuestExitReason::ReturnedFromEntry);
    EXPECT_EQ(o.status.exit_code, 0x7001u);

    const ConsoleRuntimeCounters& c = o.counters;
    EXPECT_EQ(c.runtime_initialize_calls, 1u);
    EXPECT_EQ(c.runtime_uninitialize_calls, 1u);
    EXPECT_EQ(c.api_initialize_calls, 1u);
    EXPECT_EQ(c.api_uninitialize_calls, 1u);
    // Twenty queries: the task-queue area twice, the system area through both of its interface
    // identifiers, the analytics area, one area nobody implements (those six: five served), the user
    // area (its main object under both identifiers, the gamertag object, the devices object), the
    // game area (title, feature checks, invites, events), one mismatched pair (the feature checks'
    // provider with the invites' interface), the storage area under both of its interface identifiers,
    // the package area and the game-save area under both of its interface identifiers: eighteen
    // served, two not. (Eighteen and sixteen before the game-save area.) Then four more, all served: the
    // networking area under both of its interface identifiers, the HDR object and the display shell
    // object: twenty-four queries, twenty-two served.
    // Five more: the game UI area twice (one object, one identifier pair) and the speech synthesis area once,
    // all served, and each provider's own id asked as the interface, which is not a pair either area answers
    // (two not served): twenty-nine queries, twenty-five served, four not.
    EXPECT_EQ(c.api_queries, 29u);
    EXPECT_EQ(c.api_queries_served, 25u);
    EXPECT_EQ(c.api_queries_unimplemented, 4u);
    // Calls that did not do their work, one per recorded gap: the system slot 0x30, the user slot 0x30
    // (maximum users), the game title slot 0x20 (launch a new game), the package enumeration of the game
    // kind and the package slot 0x98 (remove chunks), and the game-save blocking forms 0x18 (initialise)
    // and 0xd8 (submit), with or without a data root: seven. (The storage path slots 0x18 and 0x20 were two
    // more with a data root until the folder became a mounted drive.) (Before provider threads existed the system slot was one of
    // four: a thread-pool queue, a serialized queue, a callback on the process queue and that slot; the
    // first three are implemented now.)
    // The networking and display areas add seven calls in six lines (security information in its two forms
    // is one line, the certificate check, a networking slot beyond the table, HDR slot 0x18, a URI launch
    // and a timeout deferral closed twice): fourteen calls, thirteen lines.
    // The game UI area adds seven calls in seven lines (the profile card, the cancelled text entry, and the
    // message dialog 0x18 / 0x20, the error dialog 0x70 / 0x78 and the player picker 0x58, which are not
    // implemented without a host) and the speech synthesis area five calls in three lines (a voice selected in two
    // forms is one line, a stream from text and from SSML one, the closed caption slot 0x18 one): twenty-six
    // calls, twenty-three lines. (Twenty-three and twenty before the dialog slots were pinned one by one: only
    // 0x18 was called then.)
    EXPECT_EQ(c.service_method_gap_calls, 26u);
    EXPECT_EQ(c.error_reports, 0u);
    EXPECT_EQ(c.device_create_calls, 0u);

    std::string listed;
    for (const auto& g : o.gaps) {
        listed += g + "; ";
    }
    ASSERT_EQ(o.gaps.size(), 23u) << listed;
    EXPECT_EQ(o.gaps[0], "system method at table offset 0x30 not implemented");
    EXPECT_EQ(o.gaps[1], "user method at table offset 0x30 not implemented");
    EXPECT_EQ(o.gaps[2], "game title method at table offset 0x20 not implemented");
    std::size_t next = 3;
    EXPECT_EQ(o.gaps[next++],
              "package method at table offset 0x138 not implemented for the game kind: the title's own package would be listed");
    EXPECT_EQ(o.gaps[next++], "package method at table offset 0x98 not implemented");
    EXPECT_EQ(o.gaps[next++], "game save method at table offset 0x18 not implemented");
    EXPECT_EQ(o.gaps[next++], "game save method at table offset 0xd8 not implemented");
    EXPECT_EQ(o.gaps[next++], "networking security information: needs the Xbox network service, not reachable offline");
    EXPECT_EQ(o.gaps[next++], "networking certificate verification: no security information exists offline, no certificate passes");
    EXPECT_EQ(o.gaps[next++], "networking method at table offset 0x90 not implemented");
    EXPECT_EQ(o.gaps[next++], "display hdr method at table offset 0x18 not implemented");
    EXPECT_EQ(o.gaps[next++], "display shell: launching a URI is not supported (no browser or store is reached from a title)");
    EXPECT_EQ(o.gaps[next++], "display shell: a timeout deferral handle that is not live was closed");
    EXPECT_EQ(o.gaps[next++], "game ui profile card: no UI is shown, the card was not displayed");
    EXPECT_EQ(o.gaps[next++], "game ui text entry: no UI is shown and no text can be typed, completed as cancelled (E_ABORT)");
    EXPECT_EQ(o.gaps[next++], "game ui method at table offset 0x18 not implemented");
    EXPECT_EQ(o.gaps[next++], "game ui method at table offset 0x20 not implemented");
    EXPECT_EQ(o.gaps[next++], "game ui method at table offset 0x70 not implemented");
    EXPECT_EQ(o.gaps[next++], "game ui method at table offset 0x78 not implemented");
    EXPECT_EQ(o.gaps[next++], "game ui method at table offset 0x58 not implemented");
    EXPECT_EQ(o.gaps[next++], "speech synthesis: no voice is installed, a voice cannot be selected");
    EXPECT_EQ(o.gaps[next++], "speech synthesis: no audio is produced (no speech engine), a stream cannot be created");
    EXPECT_EQ(o.gaps[next++], "speech synthesis method at table offset 0x18 not implemented");
    // Whatever deferral the guest left held is released by now.
    EXPECT_EQ(pz::abi::console_services::ConsoleServices::display_power_requests_open(), 0u);

    ASSERT_EQ(o.asked.size(), 4u);
    EXPECT_EQ(console_guid_text(o.asked[0].provider), "70726f62-0003-4000-8000-505a70726f62");
    EXPECT_EQ(console_guid_text(o.asked[0].interface_id), "70726f62-0004-4000-8000-505a70726f62");
    EXPECT_EQ(console_guid_text(o.asked[1].provider), "8836fe87-edb9-4fe3-8dad-05f0d2cd5b40");
    EXPECT_EQ(console_guid_text(o.asked[1].interface_id), "0651aae2-4012-4077-bf84-8b9097090e2c");
    EXPECT_EQ(console_guid_text(o.asked[2].provider), "dfcd4649-4ff8-4043-ba07-35d607df98b0");
    EXPECT_EQ(console_guid_text(o.asked[2].interface_id), "dfcd4649-4ff8-4043-ba07-35d607df98b0");
    EXPECT_EQ(console_guid_text(o.asked[3].provider), "3e241977-6237-41e9-8559-102c2d9983f1");
    EXPECT_EQ(console_guid_text(o.asked[3].interface_id), "3e241977-6237-41e9-8559-102c2d9983f1");
}

// Screen timeout deferrals are real Windows display power requests: two held at once while the probe
// sleeps, one after it closed the first, none after the run - the second was released when the guest
// process ended, not by the guest. Watched from outside the guest while it runs.
TEST(ConsoleServices, DisplayTimeoutDeferralsAreWindowsPowerRequestsReleasedOnCloseAndAtExit) {
    using pz::abi::console_services::ConsoleServices;
    ASSERT_EQ(ConsoleServices::display_power_requests_open(), 0u);
    const std::uint64_t created_before = ConsoleServices::display_power_requests_created();
    auto console = ConsoleRuntimeProvider::create();
    ASSERT_TRUE(console.has_value());

    std::atomic<bool> stop{false};
    std::atomic<bool> saw_two{false};
    std::atomic<bool> saw_one_after_two{false};
    std::thread watcher{[&] {
        while (!stop.load()) {
            const std::uint64_t open = ConsoleServices::display_power_requests_open();
            if (open >= 2u) {
                saw_two = true;
            } else if (open == 1u && saw_two.load()) {
                saw_one_after_two = true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
    }};
    Outcome o;
    run_probe(**console, o, L"console_services_nostorage_app.exe");
    stop = true;
    watcher.join();
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    expect_pinned(o);
    EXPECT_EQ(ConsoleServices::display_power_requests_created() - created_before, 2u);
    EXPECT_TRUE(saw_two.load());
    EXPECT_TRUE(saw_one_after_two.load());
    EXPECT_EQ(ConsoleServices::display_power_requests_open(), 0u);
}

// What a run leaves under the data root: the title's folder with its files untouched, nothing else, and
// nothing inside the package directory.
void expect_data_root_untouched(const DataRoot& root, const char* title_id_text) {
    std::vector<std::string> names;
    for (const auto& e : fs::directory_iterator(root.path())) {
        names.push_back(e.path().filename().string());
    }
    ASSERT_EQ(names.size(), 1u);
    EXPECT_EQ(names[0], title_id_text);
    const fs::path storage = root.path() / title_id_text / "storage";
    EXPECT_TRUE(fs::is_directory(storage));
    EXPECT_FALSE(fs::exists(fs::path{PZ_CONSOLE_SERVICES_PAYLOAD_DIR} / title_id_text));
}

TEST(ConsoleServices, ProbeGuestCallsTheTaskQueueSystemAnalyticsUserGameStorageAndPackageAreas) {
    DataRoot root;
    root.prepare_title_folder("5A000001");
    auto console = ConsoleRuntimeProvider::create(storage_config(root.path()));
    ASSERT_TRUE(console.has_value());
    Outcome o;
    run_probe(**console, o);
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    expect_pinned(o);
    expect_data_root_untouched(root, "5A000001");
    // The run only looked: both files are as they were.
    EXPECT_EQ(fs::file_size(root.path() / "5A000001" / "storage" / "save.dat"), 100u);
    EXPECT_EQ(fs::file_size(root.path() / "5A000001" / "storage" / "slot" / "x.dat"), 25u);
}

// The title's folder is made on demand by the space query, under <data root>/<title id>/storage and
// nowhere else; the probe finds it empty ("fresh" on its command line).
TEST(ConsoleServices, StorageFolderIsCreatedOnDemandUnderTheDataRoot) {
    DataRoot root;
    auto console = ConsoleRuntimeProvider::create(storage_config(root.path()));
    ASSERT_TRUE(console.has_value());
    ASSERT_TRUE(fs::is_empty(root.path()));
    Outcome o;
    run_probe(**console, o, L"console_services_app.exe", {L"fresh"});
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    expect_pinned(o);
    expect_data_root_untouched(root, "5A000001");
    EXPECT_TRUE(fs::is_empty(root.path() / "5A000001" / "storage"));
}

// Without a data root there is no persistent storage: every storage method says so, and nothing is
// created - not under the package, not where the run started.
TEST(ConsoleServices, NoDataRootMeansNoStorageAndNothingIsCreated) {
    auto console = ConsoleRuntimeProvider::create();
    ASSERT_TRUE(console.has_value());
    const fs::path cwd_before = fs::current_path();
    Outcome o;
    run_probe(**console, o, L"console_services_nostorage_app.exe");
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    expect_pinned(o);
    EXPECT_FALSE(fs::exists(fs::path{PZ_CONSOLE_SERVICES_PAYLOAD_DIR} / "5A000001"));
    EXPECT_FALSE(fs::exists(cwd_before / "5A000001"));
    for (const auto& g : o.gaps) {
        EXPECT_EQ(g.find("persistent local storage"), std::string::npos) << g;
    }
}

// A data root inside the title's package is refused like a missing one - this runtime never writes
// inside the package - and the refusal is recorded once.
TEST(ConsoleServices, DataRootInsideThePackageIsRefused) {
    const fs::path inside = fs::path{PZ_CONSOLE_SERVICES_PAYLOAD_DIR} / ("pz_storage_inside_" + std::to_string(GetCurrentProcessId()));
    ASSERT_FALSE(fs::exists(inside));
    auto console = ConsoleRuntimeProvider::create(storage_config(inside));
    ASSERT_TRUE(console.has_value());
    Outcome o;
    run_probe(**console, o, L"console_services_nostorage_app.exe");
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    EXPECT_EQ(o.status.reason, GuestExitReason::ReturnedFromEntry);
    EXPECT_EQ(o.status.exit_code, 0x7001u);
    EXPECT_FALSE(fs::exists(inside));
    unsigned refusals = 0;
    unsigned save_refusals = 0;
    for (const auto& g : o.gaps) {
        refusals += g == "persistent local storage: the data root lies inside the package; storage refused" ? 1u : 0u;
        save_refusals += g == "game save: the data root lies inside the package; saves refused" ? 1u : 0u;
    }
    EXPECT_EQ(refusals, 1u);
    EXPECT_EQ(save_refusals, 1u);  // game-save initialisation failed with the refusal recorded; nothing was created
}

// console.profile and the title's id: what the run is configured with is what the title is told (the
// analytics area's device form, the game area's title id). console_services_s_app.exe is the probe
// expecting "Xbox Series S" and title id 5A0000C3: it passes on such a run only, the default probe on
// a Series X run that states no title id only (0x2C1 is the step comparing the form, 0x323 the one
// comparing the title id).
TEST(ConsoleServices, ConsoleProfileAndTitleIdAreWhatTheTitleIsTold) {
    DataRoot root;
    root.prepare_title_folder("5A0000C3");  // the title's folder is named by its own id
    ConsoleRuntimeConfig cfg = storage_config(root.path());
    cfg.profile = pz::core::TargetConsoleProfile::SeriesS;
    cfg.title_id = 0x5A0000C3u;
    auto series_s = ConsoleRuntimeProvider::create(cfg);
    ASSERT_TRUE(series_s.has_value());
    Outcome s_on_s;
    run_probe(**series_s, s_on_s, L"console_services_s_app.exe");
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    expect_pinned(s_on_s);

    Outcome x_on_s;
    run_probe(**series_s, x_on_s);
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    EXPECT_EQ(x_on_s.status.reason, GuestExitReason::ReturnedFromEntry);
    EXPECT_EQ(x_on_s.status.exit_code, 0x2C1u);

    auto series_x = ConsoleRuntimeProvider::create();
    ASSERT_TRUE(series_x.has_value());
    Outcome s_on_x;
    run_probe(**series_x, s_on_x, L"console_services_s_app.exe");
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    EXPECT_EQ(s_on_x.status.reason, GuestExitReason::ReturnedFromEntry);
    EXPECT_EQ(s_on_x.status.exit_code, 0x2C1u);

    // Series S without a stated title id: the form is right, the title id is the neutral one.
    ConsoleRuntimeConfig no_id{};
    no_id.profile = pz::core::TargetConsoleProfile::SeriesS;
    auto series_s_no_id = ConsoleRuntimeProvider::create(no_id);
    ASSERT_TRUE(series_s_no_id.has_value());
    Outcome s_without_id;
    run_probe(**series_s_no_id, s_without_id, L"console_services_s_app.exe");
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    EXPECT_EQ(s_without_id.status.reason, GuestExitReason::ReturnedFromEntry);
    EXPECT_EQ(s_without_id.status.exit_code, 0x323u);
}

// The areas belong to one guest process: a second guest on the same provider starts from scratch (no
// queue, call or reference count of the first is left), and nothing of the first runs afterwards.
TEST(ConsoleServices, AreasEndWithTheGuestProcess) {
    DataRoot root;
    root.prepare_title_folder("5A000001");
    auto console = ConsoleRuntimeProvider::create(storage_config(root.path()));
    ASSERT_TRUE(console.has_value());
    Outcome first;
    run_probe(**console, first);
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    expect_pinned(first);
    Outcome second;
    run_probe(**console, second);
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    expect_pinned(second);
}

// The provider threads of the thread-pool and serialized ports end with the guest process: the probe
// starts them (it waits for callbacks on them), and no thread of this process is left afterwards.
TEST(ConsoleServices, ProviderThreadsEndWithTheGuestProcess) {
    DataRoot root;
    root.prepare_title_folder("5A000001");
    auto console = ConsoleRuntimeProvider::create(storage_config(root.path()));
    ASSERT_TRUE(console.has_value());
    const unsigned before = thread_count();
    Outcome o;
    run_probe(**console, o);
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    expect_pinned(o);
    unsigned after = thread_count();
    for (int i = 0; i < 200 && after > before; ++i) {
        Sleep(10);
        after = thread_count();
    }
    EXPECT_LE(after, before);
}

// ---- game saves (console_service_gamesave.cpp) ----------------------------------------------------------

// FNV-1a over the bytes of a name: how the area makes a folder name unique (written again here on purpose:
// the layout on disk is what a later runtime version must still find).
std::string folder_for(std::string_view readable, std::string_view name) {
    std::uint64_t hash = 0xcbf29ce484222325ull;
    for (const char c : name) {
        hash = (hash ^ static_cast<std::uint64_t>(static_cast<unsigned char>(c))) * 0x100000001b3ull;
    }
    char tail[24]{};
    std::snprintf(tail, sizeof(tail), "~%016llx", static_cast<unsigned long long>(hash));
    return std::string{readable} + tail;
}

std::vector<std::string> names_in(const fs::path& dir) {
    std::vector<std::string> names;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        names.push_back(e.path().filename().string());
    }
    std::sort(names.begin(), names.end());
    return names;
}

std::string read_text(const fs::path& file) {
    std::ifstream in{file, std::ios::binary};
    return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

// What the probe's second update leaves in "pz_probe/slot_1": blobs in name order (the blob that would
// escape as a file name, a, c, zero), the bytes the probe wrote.
std::string pattern_a2() {
    std::string s;
    for (unsigned i = 0; i < 64; ++i) {
        s.push_back(static_cast<char>(0xA2u ^ i));
    }
    return s;
}

// The tree under the saves folder has only names made of letters, digits, '%', '~', '-' and '_' (no dot, no
// colon, no separator out of a guest's name), and no leftover of an unfinished version unless `leftovers`.
void expect_safe_names(const fs::path& root, bool leftovers = false) {
    std::error_code ec;
    for (const auto& e : fs::recursive_directory_iterator(root, ec)) {
        const std::string name = e.path().filename().string();
        const bool staged = name.size() > 4 && name.compare(name.size() - 4, 4, ".new") == 0;
        if (staged && leftovers) {
            continue;
        }
        for (const char c : name) {
            const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '%' || c == '~' || c == '-' ||
                            c == '_';
            EXPECT_TRUE(ok) << e.path().string();
        }
    }
}

// The layout the probe leaves, with the version folders the container has reached.
void expect_saves(const fs::path& data_root, unsigned slot_version, unsigned con_version) {
    const fs::path title = data_root / "5A000001";
    EXPECT_EQ(names_in(title), (std::vector<std::string>{"saves", "storage"}));
    const fs::path user = title / "saves";
    ASSERT_EQ(names_in(user), (std::vector<std::string>{"0009000000000001"}));
    // Two configurations: the default one and the one named "../../escape", stored as an ordinary folder.
    const std::string def = folder_for("default", "default");
    const std::string escaped = folder_for("%2E%2E%2F%2E%2E%2Fescape", "../../escape");
    std::vector<std::string> configs = {def, escaped};
    std::sort(configs.begin(), configs.end());
    ASSERT_EQ(names_in(user / "0009000000000001"), configs);
    EXPECT_TRUE(names_in(user / "0009000000000001" / escaped).empty());  // nothing was stored there

    const fs::path root = user / "0009000000000001" / def;
    const std::string con = folder_for("CON", "CON");
    const std::string slot = folder_for("pz_probe%2Fslot_1", "pz_probe/slot_1");
    std::vector<std::string> containers = {con, slot};
    std::sort(containers.begin(), containers.end());
    ASSERT_EQ(names_in(root), containers);  // the deleted container and every leftover are gone

    // The container's current version alone, its blobs as files 0..3 and a manifest that has the exact names.
    const std::string slot_v = "v" + std::to_string(slot_version);
    ASSERT_EQ(names_in(root / slot), (std::vector<std::string>{slot_v}));
    EXPECT_EQ(names_in(root / slot / slot_v), (std::vector<std::string>{"0", "1", "2", "3", "manifest"}));
    EXPECT_EQ(read_text(root / slot / slot_v / "0"), std::string("\x01\x02\x03", 3));
    EXPECT_EQ(read_text(root / slot / slot_v / "1"), pattern_a2());
    EXPECT_EQ(read_text(root / slot / slot_v / "2"), std::string("\x01\x02\x03\x04\x05", 5));
    EXPECT_EQ(fs::file_size(root / slot / slot_v / "3"), 0u);
    const std::string manifest = read_text(root / slot / slot_v / "manifest");
    EXPECT_NE(manifest.find("pz_probe/slot_1"), std::string::npos);
    EXPECT_NE(manifest.find("Probe slot"), std::string::npos);
    EXPECT_NE(manifest.find("..\\..\\evil:stream/..\\x"), std::string::npos);  // exact, and only in here
    const std::string con_v = "v" + std::to_string(con_version);
    ASSERT_EQ(names_in(root / con), (std::vector<std::string>{con_v}));
    EXPECT_EQ(names_in(root / con / con_v), (std::vector<std::string>{"0", "manifest"}));
    EXPECT_EQ(read_text(root / con / con_v / "0"), pattern_a2().substr(0, 10));
}

// A run stores its saves under <data root>/<title id>/saves, in a layout that keeps every name the guest
// chose out of the file system, and a later run of the same data root reads them back byte for byte.
TEST(ConsoleServices, GameSavesAreStoredOnTheHostAndALaterRunReadsThemBack) {
    DataRoot root;
    {
        auto console = ConsoleRuntimeProvider::create(storage_config(root.path()));
        ASSERT_TRUE(console.has_value());
        Outcome first;
        run_probe(**console, first, L"console_services_app.exe", {L"fresh"});
        if (::testing::Test::HasFatalFailure()) {
            return;
        }
        expect_pinned(first);
        expect_data_root_untouched(root, "5A000001");
        expect_saves(root.path(), 2u, 1u);
        expect_safe_names(root.path() / "5A000001" / "saves");
    }
    // A second run, a provider of its own, the title's storage folder as the probe expects it when not fresh.
    root.prepare_title_folder("5A000001");
    {
        auto console = ConsoleRuntimeProvider::create(storage_config(root.path()));
        ASSERT_TRUE(console.has_value());
        Outcome second;
        run_probe(**console, second, L"console_services_app.exe", {L"again"});
        if (::testing::Test::HasFatalFailure()) {
            return;
        }
        expect_pinned(second);  // 0x7001 includes: the first run's saves were there, exactly
        expect_data_root_untouched(root, "5A000001");
        expect_saves(root.path(), 4u, 2u);  // two new versions each, the older ones removed
        expect_safe_names(root.path() / "5A000001" / "saves");
    }
}

// "again" with nothing stored is a failing run (step 0x38B): the probe really reads what an earlier run left.
TEST(ConsoleServices, GameSavesOfAnEarlierRunAreNotInventedByALaterOne) {
    DataRoot root;
    root.prepare_title_folder("5A000001");
    auto console = ConsoleRuntimeProvider::create(storage_config(root.path()));
    ASSERT_TRUE(console.has_value());
    Outcome o;
    run_probe(**console, o, L"console_services_app.exe", {L"again"});
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    EXPECT_EQ(o.status.reason, GuestExitReason::ReturnedFromEntry);
    EXPECT_EQ(o.status.exit_code, 0x38Bu);
}

// A submit that cannot be made leaves the saves as they were: the host holds the folder the next version
// would be staged in, so the submit fails (E_GS_NO_ACCESS, step 0x3B1 passes) and the old version reads
// back unchanged; once the folder is free, the next run commits over what the failed one left behind.
TEST(ConsoleServices, AFailedSubmitLeavesTheOldVersionAndTheNextRunRecovers) {
    DataRoot root;
    {
        auto console = ConsoleRuntimeProvider::create(storage_config(root.path()));
        ASSERT_TRUE(console.has_value());
        Outcome first;
        run_probe(**console, first, L"console_services_app.exe", {L"fresh"});
        if (::testing::Test::HasFatalFailure()) {
            return;
        }
        expect_pinned(first);
    }
    root.prepare_title_folder("5A000001");
    const std::string slot = folder_for("pz_probe%2Fslot_1", "pz_probe/slot_1");
    const fs::path slot_dir =
        root.path() / "5A000001" / "saves" / "0009000000000001" / folder_for("default", "default") / slot;
    ASSERT_TRUE(fs::is_directory(slot_dir / "v2"));
    const fs::path staged = slot_dir / "v3.new";
    fs::create_directories(staged);
    // Held without sharing: nothing can delete the staged folder while it is open.
    HANDLE held = CreateFileW((staged / "0").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(held, INVALID_HANDLE_VALUE);
    {
        auto console = ConsoleRuntimeProvider::create(storage_config(root.path()));
        ASSERT_TRUE(console.has_value());
        Outcome locked;
        run_probe(**console, locked, L"console_services_app.exe", {L"again", L"locked"});
        if (::testing::Test::HasFatalFailure()) {
            CloseHandle(held);
            return;
        }
        expect_pinned(locked);
    }
    // The old version is intact, no new version appeared, the staged folder is as the host left it.
    EXPECT_EQ(names_in(slot_dir), (std::vector<std::string>{"v2", "v3.new"}));
    EXPECT_EQ(names_in(slot_dir / "v2"), (std::vector<std::string>{"0", "1", "2", "3", "manifest"}));
    EXPECT_EQ(read_text(slot_dir / "v2" / "1"), pattern_a2());
    CloseHandle(held);
    {
        auto console = ConsoleRuntimeProvider::create(storage_config(root.path()));
        ASSERT_TRUE(console.has_value());
        Outcome recovered;
        run_probe(**console, recovered, L"console_services_app.exe", {L"again"});
        if (::testing::Test::HasFatalFailure()) {
            return;
        }
        expect_pinned(recovered);
        expect_saves(root.path(), 4u, 2u);  // v3 and v4 were made by this run's updates; the leftover is gone
    }
}

// ---- the message and error dialogs, with a host that shows them -------------------------------------------------------

// A scripted person: it answers the dialogs a probe opens (see StepGameUiDialogs in console_services_app.c).
// It answers from a thread of its own after a delay, as the overlay does from the presenting thread.
class ScriptedPerson final : public GameUiHost {
public:
    struct Seen {
        std::uint64_t id{0};
        GameUiMessageDialog dialog{};
    };

    ~ScriptedPerson() override {
        for (auto& t : threads_) t.join();
    }

    // Calls the host takes and then cannot draw (the test sets them): `failed` runs instead of `chosen`.
    std::set<std::size_t> undrawable_calls;

    bool show_message_dialog(std::uint64_t id, GameUiMessageDialog dialog, Chosen chosen, Failed failed) noexcept override {
        std::lock_guard lk{mu_};
        seen_.push_back({id, dialog});
        const std::size_t call = seen_.size();
        if (undrawable_calls.count(call) != 0u) {
            threads_.emplace_back([failed = std::move(failed)] {
                std::this_thread::sleep_for(std::chrono::milliseconds{100});
                failed();
            });
            return true;
        }
        if (call == 5u) {
            return false;  // the host has no room: the call must fail, nobody is answered for
        }
        if (call == 4u || call == 6u) {
            return true;  // never answered: the probe cancels call 4, and leaves call 6 open at exit
        }
        const std::uint32_t pick = call == 1u ? 1u : 0u;  // call 2: the second shown button is `Third`
        const std::uint32_t second_shown = call == 2u ? 1u : pick;
        threads_.emplace_back([chosen = std::move(chosen), second_shown] {
            std::this_thread::sleep_for(std::chrono::milliseconds{100});
            chosen(second_shown);
        });
        return true;
    }

    void withdraw_dialog(std::uint64_t id) noexcept override {
        std::lock_guard lk{mu_};
        withdrawn_.push_back(id);
    }

    [[nodiscard]] std::vector<Seen> seen() const {
        std::lock_guard lk{mu_};
        return seen_;
    }
    [[nodiscard]] std::vector<std::uint64_t> withdrawn() const {
        std::lock_guard lk{mu_};
        return withdrawn_;
    }

private:
    mutable std::mutex mu_;
    std::vector<Seen> seen_;
    std::vector<std::uint64_t> withdrawn_;
    std::vector<std::thread> threads_;
};

TEST(ConsoleServices, MessageAndErrorDialogsEndWithTheButtonAPersonChoseAndFailWhenNotShown) {
    using pz::abi::console_services::ConsoleServices;
    ScriptedPerson person;
    ConsoleServices::set_game_ui_host(&person);
    auto console = ConsoleRuntimeProvider::create();
    ASSERT_TRUE(console.has_value());
    Outcome o;
    run_probe(**console, o, L"console_services_nostorage_app.exe", {L"dialogs"});
    ConsoleServices::set_game_ui_host(nullptr);
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    // Every step of the probe passed: the pending call, the buttons the person chose (the second shown button
    // of three, the second shown of two that were the title's First and Third), the error dialog, the cancelled
    // call, the refused one and the invalid arguments.
    EXPECT_EQ(o.status.reason, GuestExitReason::ReturnedFromEntry);
    EXPECT_EQ(o.status.exit_code, 0x7001u);

    const auto seen = person.seen();
    ASSERT_EQ(seen.size(), 5u) << "the invalid calls never reach the host";
    EXPECT_EQ(seen[0].dialog.title, "Choose");
    EXPECT_EQ(seen[0].dialog.text, "Pick one");
    EXPECT_EQ(seen[0].dialog.buttons, (std::vector<std::string>{"Yes", "No", "Later"}));
    EXPECT_EQ(seen[0].dialog.default_button, 0u);
    EXPECT_EQ(seen[0].dialog.cancel_button, 2u);
    // An absent middle button is not shown; default and cancel are positions among the shown buttons.
    EXPECT_EQ(seen[1].dialog.buttons, (std::vector<std::string>{"First", "Third"}));
    EXPECT_EQ(seen[1].dialog.default_button, 1u);
    EXPECT_EQ(seen[1].dialog.cancel_button, 0u);
    // The error dialog is this runtime's own presentation of the code.
    EXPECT_EQ(seen[2].dialog.title, "Error");
    EXPECT_EQ(seen[2].dialog.text, "ctx\n\nError code: 0x80070005");
    EXPECT_EQ(seen[2].dialog.buttons, (std::vector<std::string>{"OK"}));
    // The cancelled call was withdrawn at the host, and only that one.
    EXPECT_EQ(person.withdrawn(), (std::vector<std::uint64_t>{seen[3].id}));
    // The refusal is recorded once; the dialog slots are not "not implemented" any more.
    bool refusal = false;
    for (const auto& g : o.gaps) {
        refusal = refusal || g == "game ui dialog: the host could not show it, the call failed (E_FAIL)";
        EXPECT_NE(g, "game ui method at table offset 0x18 not implemented");
        EXPECT_NE(g, "game ui method at table offset 0x70 not implemented");
    }
    EXPECT_TRUE(refusal);
}

// A dialog the host took and then cannot draw ends the title's call with a failure, not with a button; the gap is
// recorded once however many dialogs failed; the next dialog works.
TEST(ConsoleServices, ADialogTheHostCannotDrawFailsTheCallWithNoButtonAndIsRecordedOnce) {
    using pz::abi::console_services::ConsoleServices;
    ScriptedPerson person;
    person.undrawable_calls = {1u, 2u};
    ConsoleServices::set_game_ui_host(&person);
    auto console = ConsoleRuntimeProvider::create();
    ASSERT_TRUE(console.has_value());
    Outcome o;
    run_probe(**console, o, L"console_services_nostorage_app.exe", {L"undrawable"});
    ConsoleServices::set_game_ui_host(nullptr);
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    EXPECT_EQ(o.status.reason, GuestExitReason::ReturnedFromEntry);
    EXPECT_EQ(o.status.exit_code, 0x7001u);
    EXPECT_EQ(person.seen().size(), 3u);
    EXPECT_TRUE(person.withdrawn().empty()) << "the host dropped them itself; the service has nothing to withdraw";
    std::size_t recorded = 0;
    for (const auto& g : o.gaps) {
        if (g == "game ui dialog: the host could not draw it, the call failed (E_FAIL)") ++recorded;
    }
    EXPECT_EQ(recorded, 1u);
}

TEST(ConsoleServices, ADialogStillOpenWhenTheGuestEndsIsWithdrawnUnansweredAndARemovedHostIsNeverAsked) {
    using pz::abi::console_services::ConsoleServices;
    {
        ScriptedPerson person;
        ConsoleServices::set_game_ui_host(&person);
        auto console = ConsoleRuntimeProvider::create();
        ASSERT_TRUE(console.has_value());
        Outcome o;
        run_probe(**console, o, L"console_services_nostorage_app.exe", {L"dialogs", L"leave"});
        ConsoleServices::set_game_ui_host(nullptr);
        if (::testing::Test::HasFatalFailure()) {
            return;
        }
        EXPECT_EQ(o.status.exit_code, 0x7001u);
        const auto seen = person.seen();
        ASSERT_EQ(seen.size(), 6u);
        // The cancelled one (call 4) and the one left open (call 6): withdrawn, never answered.
        EXPECT_EQ(person.withdrawn(), (std::vector<std::uint64_t>{seen[3].id, seen[5].id}));
    }
    // A host that was removed is not asked: the dialog slots are the recorded gaps again.
    ScriptedPerson person;
    ConsoleServices::set_game_ui_host(&person);
    ConsoleServices::set_game_ui_host(nullptr);
    auto console = ConsoleRuntimeProvider::create();
    ASSERT_TRUE(console.has_value());
    Outcome o;
    run_probe(**console, o, L"console_services_nostorage_app.exe");
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    EXPECT_EQ(o.status.exit_code, 0x7001u);
    EXPECT_TRUE(person.seen().empty());
    bool slot18 = false;
    for (const auto& g : o.gaps) slot18 = slot18 || g == "game ui method at table offset 0x18 not implemented";
    EXPECT_TRUE(slot18);
}

}  // namespace
