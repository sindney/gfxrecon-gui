// D3D12 capture-library staging: device-free checks over temporary directories.
#include "capture/d3d12_capture.h"
#include "core/artifacts.h"

#include <algorithm>
#include <fstream>
#include <functional>
#include <future>
#include <atomic>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace gfx::tests {
namespace {
namespace fs = std::filesystem;
#define CHECK(x) do { if (!(x)) throw std::runtime_error("Check failed: " #x); } while (false)

const char* const kLibraries[] = {"d3d12.dll", "dxgi.dll", "d3d12_capture.dll"};
const std::vector<std::string> kLibraryNames = {"d3d12.dll", "d3d12_capture.dll", "dxgi.dll"};

void Write(const fs::path& file, const std::string& text) {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    if (!(out << text)) throw std::runtime_error("Cannot write " + file.u8string());
}
std::string Read(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}
std::vector<std::string> Names(const fs::path& directory) {
    std::vector<std::string> names;
    for (const auto& entry : fs::directory_iterator(directory)) names.push_back(entry.path().filename().u8string());
    std::sort(names.begin(), names.end());
    return names;
}
// Runs a group and prints which one is running, so a failure names its group.
void Group(const char* name, const std::function<void()>& body) {
    std::cout << "  staging: " << name << std::endl;
    body();
}
bool ThrowsCode(const std::function<void()>& action, const std::string& code) {
    try { action(); } catch (const D3D12StageError& error) { return error.code() == code; }
    return false;
}
// Replaces the owning process id in a journal so it looks like a controller that died.
void SetJournalOwner(const fs::path& file, uint64_t ownerPid) {
    const auto journal = ReadD3D12StageJournal(file);
    for (const auto& path : {file, journal.directory / ".gfxrecon-d3d12-stage" / "claim.json"}) {
        Json document;
        { std::ifstream in(path, std::ios::binary); in >> document; }
        document["owner_pid"] = ownerPid;
        Write(path, document.dump(2));
    }
}

struct Fixture {
    fs::path root, sessions, session, libraries, target;
    Fixture(const fs::path& base, const std::string& name)
        : root(base / name), sessions(root / "sessions"), session(sessions / "session-a"),
          libraries(root / "libraries"), target(root / "app") {
        fs::remove_all(root);
        fs::create_directories(session);
        fs::create_directories(libraries);
        fs::create_directories(target);
        for (const auto* library : kLibraries) Write(libraries / library, std::string("library-") + library);
        Write(target / "game.exe", "game");
        Write(target / "data.bin", "data");
    }
    ~Fixture() { std::error_code ignored; fs::remove_all(root, ignored); }
    D3D12StageOptions Options(const fs::path& sessionDirectory = {}) const {
        D3D12StageOptions options;
        options.sessionDirectory = sessionDirectory.empty() ? session : sessionDirectory;
        options.libraryDirectory = libraries;
        options.targetDirectory = target;
        options.sessionsRoot = sessions;
        return options;
    }
    // Names in the application directory that are not the application's own files.
    std::vector<std::string> Staged() const {
        std::vector<std::string> names;
        for (const auto& name : Names(target))
            if (name != "game.exe" && name != "data.bin" && name != ".gfxrecon-d3d12-stage") names.push_back(name);
        return names;
    }
    bool AllPlaced() const {
        for (const auto* library : kLibraries)
            if (Read(target / library) != std::string("library-") + library) return false;
        return true;
    }
};

void CleanPlacementAndRemoval(const fs::path& base) {
    Fixture f(base, "clean");
    const auto before = Names(f.target);
    D3D12Stage stage(f.Options());
    stage.Begin();
    CHECK(f.Staged() == kLibraryNames);
    CHECK(Read(f.target / "game.exe") == "game" && Read(f.target / "data.bin") == "data");
    const auto journal = ReadD3D12StageJournal(stage.Journal());
    CHECK(journal.valid && !journal.restored && journal.directory == fs::weakly_canonical(f.target));
    CHECK(journal.files.size() == 3 && journal.ownerPid != 0);
    for (size_t i = 0; i < 3; ++i) {
        CHECK(journal.files[i].name == kLibraries[i]);
        CHECK(journal.files[i].sha256 == Sha256File(f.libraries / kLibraries[i]));
    }
    // While the session is live its journal claims the directory.
    const auto live = FindD3D12PendingRestorations(f.sessions);
    CHECK(live.size() == 1 && live[0].active && live[0].directory == fs::weakly_canonical(f.target) && live[0].files == kLibraryNames);
    CHECK(ThrowsCode([&] { RestoreD3D12Journal(stage.Journal()); }, "active_session"));
    const auto result = stage.End();
    CHECK(result.restored && result.pending.empty() && result.removed.size() == 3);
    CHECK(Names(f.target) == before);
    CHECK(ReadD3D12StageJournal(stage.Journal()).restored);
    // A second End has nothing left to do and still reports restored.
    const auto again = stage.End();
    CHECK(again.restored && again.removed.empty() && again.pending.empty());
    CHECK(Names(f.target) == before);
    CHECK(FindD3D12PendingRestorations(f.sessions).empty());
    // End without Begin never touches the application directory.
    fs::create_directories(f.sessions / "session-unused");
    D3D12Stage never(f.Options(f.sessions / "session-unused"));
    CHECK(never.End().restored);
    CHECK(Names(f.target) == before);
}

void NameConflict(const fs::path& base) {
    for (const auto* library : kLibraries) {
        Fixture f(base, std::string("conflict-") + library);
        Write(f.target / library, "the application's own library");
        const auto before = Names(f.target);
        D3D12Stage stage(f.Options());
        CHECK(ThrowsCode([&] { stage.Begin(); }, "name_conflict"));
        // Nothing was placed, nothing was removed and the existing file is untouched.
        CHECK(Names(f.target) == before);
        CHECK(Read(f.target / library) == "the application's own library");
        CHECK(!fs::exists(stage.Journal()));
    }
}

void DigestMismatch(const fs::path& base) {
    Fixture f(base, "digest");
    D3D12Stage stage(f.Options());
    stage.Begin();
    // Something replaced the staged file after placement.
    Write(f.target / "dxgi.dll", "not what was placed");
    const auto result = stage.End();
    CHECK(!result.restored && result.removed.size() == 2 && result.pending.size() == 1);
    CHECK(result.pending[0].name == "dxgi.dll" && result.pending[0].reason.find("changed") != std::string::npos);
    CHECK(Read(f.target / "dxgi.dll") == "not what was placed");
    CHECK(!fs::exists(f.target / "d3d12.dll") && !fs::exists(f.target / "d3d12_capture.dll"));
    CHECK(Read(f.target / "game.exe") == "game" && Read(f.target / "data.bin") == "data");
    const auto journal = ReadD3D12StageJournal(stage.Journal());
    CHECK(journal.valid && !journal.restored);
    // The file that remains keeps the directory claimed.
    const auto pending = FindD3D12PendingRestorations(f.sessions);
    CHECK(pending.size() == 1 && pending[0].directory == fs::weakly_canonical(f.target) &&
          pending[0].files == std::vector<std::string>({"dxgi.dll"}));
    // A second session is refused while the first journal still claims the directory.
    fs::create_directories(f.sessions / "session-b");
    D3D12Stage second(f.Options(f.sessions / "session-b"));
    CHECK(ThrowsCode([&] { second.Begin(); }, "foreign_journal"));
    CHECK(Read(f.target / "dxgi.dll") == "not what was placed");
    CHECK(!fs::exists(f.target / "d3d12.dll") && !fs::exists(f.target / "d3d12_capture.dll"));
}

void ForeignJournal(const fs::path& base) {
    Fixture f(base, "foreign");
    Fixture other(base, "foreign-other");
    other.sessions = f.sessions; // one sessions root, two application directories
    fs::create_directories(f.sessions / "session-b");
    fs::create_directories(f.sessions / "session-c");
    D3D12Stage first(other.Options(f.sessions / "session-b"));
    first.Begin();
    // A journal for a different application directory does not block this one.
    D3D12Stage stage(f.Options());
    stage.Begin();
    CHECK(f.AllPlaced() && other.AllPlaced());
    CHECK(FindD3D12PendingRestorations(f.sessions).size() == 2);
    // This session directory already holds a journal.
    CHECK(ThrowsCode([&] { D3D12Stage(f.Options()).Begin(); }, "journal_exists"));
    // Another session directory cannot claim the same application directory.
    CHECK(ThrowsCode([&] { D3D12Stage(f.Options(f.sessions / "session-c")).Begin(); }, "foreign_journal"));
    CHECK(!fs::exists(f.sessions / "session-c" / kD3D12StageJournalName));
    CHECK(f.Staged() == kLibraryNames);
    CHECK(stage.End().restored && first.End().restored);
    CHECK(FindD3D12PendingRestorations(f.sessions).empty());

    // An interrupted session: the controller died while the libraries were placed.
    Fixture dead(base, "foreign-dead");
    dead.sessions = f.sessions;
    fs::create_directories(f.sessions / "session-dead");
    D3D12Stage abandoned(dead.Options(f.sessions / "session-dead"));
    abandoned.Begin();
    SetJournalOwner(abandoned.Journal(), 0);
    const auto pending = FindD3D12PendingRestorations(f.sessions);
    CHECK(pending.size() == 1 && pending[0].ownerPid == 0 && pending[0].files == kLibraryNames);
    CHECK(pending[0].directory == fs::weakly_canonical(dead.target));
    fs::create_directories(f.sessions / "session-blocked");
    CHECK(ThrowsCode([&] { D3D12Stage(dead.Options(f.sessions / "session-blocked")).Begin(); }, "foreign_journal"));
    CHECK(dead.AllPlaced());
    // Restoring that journal removes only its own three files.
    const auto restored = RestoreD3D12Journal(abandoned.Journal());
    CHECK(restored.restored && restored.removed.size() == 3 && restored.pending.empty());
    CHECK(Names(dead.target) == std::vector<std::string>({"data.bin", "game.exe"}));
    CHECK(FindD3D12PendingRestorations(f.sessions).empty());

    // An unreadable or unrecognised journal never claims anything and cannot be restored.
    const auto broken = f.sessions / "session-dead" / kD3D12StageJournalName;
    Write(broken, "{ not json");
    CHECK(!ReadD3D12StageJournal(broken).valid);
    CHECK(FindD3D12PendingRestorations(f.sessions).empty());
    CHECK(ThrowsCode([&] { RestoreD3D12Journal(broken); }, "invalid_journal"));
    Write(broken, R"({"schema":99,"directory":"C:/x","files":[],"owner_pid":0,"restored":false})");
    CHECK(!ReadD3D12StageJournal(broken).valid);
    // A journal naming anything but the three libraries is not accepted, so a
    // restore can never reach another file in the application directory.
    Write(broken, R"({"schema":1,"directory":")" + dead.target.u8string() + R"(","files":[{"name":"../game.exe","sha256":")" +
          Sha256File(dead.target / "game.exe") + R"("}],"owner_pid":0,"restored":false})");
    CHECK(!ReadD3D12StageJournal(broken).valid);
    CHECK(ThrowsCode([&] { RestoreD3D12Journal(broken); }, "invalid_journal"));
    CHECK(Read(dead.target / "game.exe") == "game");
    CHECK(Names(dead.target) == std::vector<std::string>({"data.bin", "game.exe"}));
}

void ConcurrentClaims(const fs::path& base) {
    Fixture f(base, "concurrent");
    auto a = f.Options(f.root / "output-a" / "session");
    auto b = f.Options(f.root / "output-b" / "session");
    b.sessionsRoot = f.root / "other-settings";
    D3D12Stage first(a), second(b);
    std::promise<void> start;
    const auto ready = start.get_future().share();
    auto attempt = [&](D3D12Stage& stage) {
        ready.wait();
        try { stage.Begin(); return true; }
        catch (const D3D12StageError& error) { CHECK(error.code() == "foreign_journal"); return false; }
    };
    auto one = std::async(std::launch::async, [&] { return attempt(first); });
    auto two = std::async(std::launch::async, [&] { return attempt(second); });
    start.set_value();
    const auto aWon = one.get(), bWon = two.get();
    CHECK(aWon != bWon && f.AllPlaced());
    CHECK((aWon ? second : first).End().restored && f.AllPlaced());
    CHECK((aWon ? first : second).End().restored);
    CHECK(Names(f.target) == std::vector<std::string>({"data.bin", "game.exe"}));
}

void InterruptedPartialPlacement(const fs::path& base) {
    Fixture f(base, "partial-placement");
    D3D12Stage stage(f.Options());
    stage.Begin();
    const auto privateDir = f.target / ".gfxrecon-d3d12-stage";
    // Recreate the durable state just after the first publish and a foreign write.
    fs::rename(f.target / "dxgi.dll", privateDir / "dxgi.dll");
    fs::rename(f.target / "d3d12_capture.dll", privateDir / "d3d12_capture.dll");
    fs::copy_file(f.libraries / "dxgi.dll", f.target / "dxgi.dll");
    SetJournalOwner(stage.Journal(), 0);
    const auto result = RestoreD3D12Journal(stage.Journal());
    CHECK(result.restored && result.removed == std::vector<std::string>({"d3d12.dll"}));
    CHECK(Names(f.target) == std::vector<std::string>({"data.bin", "dxgi.dll", "game.exe"}));
    CHECK(Read(f.target / "dxgi.dll") == "library-dxgi.dll");
    // Repeating an old recovery must not remove a file installed after it ran.
    fs::copy_file(f.libraries / "d3d12.dll", f.target / "d3d12.dll");
    CHECK(RestoreD3D12Journal(stage.Journal()).restored && Read(f.target / "d3d12.dll") == "library-d3d12.dll");
}

void PendingRestoration(const fs::path& base) {
    Fixture f(base, "pending");
    D3D12Stage stage(f.Options());
    stage.Begin();
#ifdef _WIN32
    // Hold one staged library open the way a running application would.
    std::ifstream held(f.target / "dxgi.dll", std::ios::binary);
    CHECK(held.good());
    const auto started = std::chrono::steady_clock::now();
    D3D12RestoreOptions quick;
    quick.timeout = std::chrono::milliseconds(300);
    quick.interval = std::chrono::milliseconds(20);
    const auto result = stage.End(quick);
    const auto waited = std::chrono::steady_clock::now() - started;
    CHECK(!result.restored && result.removed.size() == 2 && result.pending.size() == 1);
    CHECK(result.pending[0].name == "dxgi.dll" && result.pending[0].reason.find("held") != std::string::npos);
    CHECK(result.reason.find("dxgi.dll") != std::string::npos && result.reason.find(f.target.u8string()) != std::string::npos);
    CHECK(waited >= std::chrono::milliseconds(250));
    CHECK(Read(f.target / "dxgi.dll") == "library-dxgi.dll");
    CHECK(!ReadD3D12StageJournal(stage.Journal()).restored);
    const auto pending = FindD3D12PendingRestorations(f.sessions);
    CHECK(pending.size() == 1 && pending[0].files == std::vector<std::string>({"dxgi.dll"}));
    held.close();
    // Once the application lets go, the same journal restores the directory.
    const auto finished = RestoreD3D12Journal(stage.Journal());
    CHECK(finished.restored && finished.removed == std::vector<std::string>({"dxgi.dll"}) && finished.pending.empty());
    CHECK(Names(f.target) == std::vector<std::string>({"data.bin", "game.exe"}));
    CHECK(FindD3D12PendingRestorations(f.sessions).empty());
#else
    // Without a file lock to hold, the only pending state is a file that changed,
    // which is never removed.
    Write(f.target / "dxgi.dll", "not what was placed");
    const auto result = stage.End();
    CHECK(!result.restored && result.pending.size() == 1 && result.pending[0].name == "dxgi.dll");
    CHECK(Read(f.target / "dxgi.dll") == "not what was placed");
#endif
}

void RefusalsBeforePlacement(const fs::path& base) {
    // A missing source library is refused before anything is written.
    {
        Fixture f(base, "missing-source");
        fs::remove(f.libraries / "d3d12_capture.dll");
        D3D12Stage stage(f.Options());
        CHECK(ThrowsCode([&] { stage.Begin(); }, "missing_library"));
        CHECK(f.Staged().empty() && !fs::exists(stage.Journal()));
    }
    // An application directory that does not exist is refused.
    {
        Fixture f(base, "missing-target");
        D3D12StageOptions options = f.Options();
        options.targetDirectory = f.root / "nowhere";
        D3D12Stage stage(options);
        CHECK(ThrowsCode([&] { stage.Begin(); }, "missing_directory"));
        CHECK(f.Staged().empty() && !fs::exists(stage.Journal()));
    }
    // Exercise the actual access-denied path, not the Windows read-only attribute.
    {
        Fixture f(base, "read-only");
        bool unwritable = false;
#ifdef _WIN32
        PSECURITY_DESCRIPTOR descriptor = nullptr;
        CHECK(ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(D;;0x6;;;WD)(A;;FA;;;WD)", SDDL_REVISION_1,
                                                                   &descriptor, nullptr));
        struct FreeDescriptor { PSECURITY_DESCRIPTOR value; ~FreeDescriptor() { LocalFree(value); } } free{descriptor};
        const auto locked = f.root / "locked";
        CHECK(fs::create_directory(locked));
        BOOL present = FALSE, defaulted = FALSE;
        PACL acl = nullptr;
        CHECK(GetSecurityDescriptorDacl(descriptor, &present, &acl, &defaulted) && present && acl);
        CHECK(SetNamedSecurityInfoW(const_cast<wchar_t*>(locked.c_str()), SE_FILE_OBJECT,
                                   DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                                   nullptr, nullptr, acl, nullptr) == ERROR_SUCCESS);
        struct ThreadToken {
            HANDLE process = nullptr, thread = nullptr;
            ~ThreadToken() { if (thread) { RevertToSelf(); CloseHandle(thread); } if (process) CloseHandle(process); }
        } token;
        CHECK(OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE, &token.process));
        CHECK(DuplicateTokenEx(token.process, TOKEN_ADJUST_PRIVILEGES | TOKEN_IMPERSONATE, nullptr,
                               SecurityImpersonation, TokenImpersonation, &token.thread));
        TOKEN_PRIVILEGES noPrivileges{};
        CHECK(AdjustTokenPrivileges(token.thread, TRUE, &noPrivileges, 0, nullptr, nullptr));
        CHECK(SetThreadToken(nullptr, token.thread));
        CHECK(!CreateDirectoryW((locked / "write-probe").c_str(), nullptr) && GetLastError() == ERROR_ACCESS_DENIED);
        auto options = f.Options();
        options.targetDirectory = locked;
        D3D12Stage stage(options);
        try { stage.Begin(); }
        catch (const D3D12StageError& error) {
            if (error.code() != "not_writable") throw std::runtime_error(error.code() + ": " + error.what());
            unwritable = true;
        }
        if (!unwritable) {
            stage.End();
            throw std::runtime_error("Staging was allowed in the ACL-denied directory");
        }
        CHECK(Names(locked).empty() && !fs::exists(stage.Journal()));
#else
        const auto privileged = geteuid() == 0;
        CHECK(chmod(f.target.c_str(), 0500) == 0);
        struct Restore { fs::path path; ~Restore() { chmod(path.c_str(), 0700); } } restore{f.target};
        D3D12Stage stage(f.Options());
        unwritable = !privileged && ThrowsCode([&] { stage.Begin(); }, "not_writable");
        if (!unwritable) stage.End();
#endif
        if (!unwritable) std::cout << "    (skipped: this host cannot make a directory unwritable)" << std::endl;
        CHECK(f.Staged().empty());
        CHECK(Names(f.target) == std::vector<std::string>({"data.bin", "game.exe"}));
    }
}
} // namespace

void RunD3D12CaptureTests(const std::filesystem::path& dir) {
    const auto base = dir / "d3d12-staging";
    fs::create_directories(base);
    Group("clean placement and removal", [&] { CleanPlacementAndRemoval(base); });
    Group("name conflict", [&] { NameConflict(base); });
    Group("digest mismatch", [&] { DigestMismatch(base); });
    Group("foreign journal", [&] { ForeignJournal(base); });
    Group("concurrent claims across output roots", [&] { ConcurrentClaims(base); });
    Group("interrupted partial placement", [&] { InterruptedPartialPlacement(base); });
    Group("pending restoration", [&] { PendingRestoration(base); });
    Group("refusals before placement", [&] { RefusalsBeforePlacement(base); });
    std::error_code ignored;
    fs::remove_all(base, ignored);
    std::cout << "D3D12 capture staging checks passed\n";
}
} // namespace gfx::tests
