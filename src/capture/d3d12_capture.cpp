#include "capture/d3d12_capture.h"
#include "core/artifacts.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <system_error>
#include <thread>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace gfx {
namespace {
namespace fs = std::filesystem;
const char* const kLibraries[] = {"d3d12.dll", "dxgi.dll", "d3d12_capture.dll"};

bool IsKnownLibrary(const std::string& name) {
    for (const auto* library : kLibraries) if (name == library) return true;
    return false;
}
bool IsDigest(const std::string& value) {
    return value.size() == 64 && value.find_first_not_of("0123456789abcdef") == std::string::npos;
}
fs::path Canonical(const fs::path& path) {
    std::error_code error;
    auto result = fs::weakly_canonical(path, error);
    if (error) result = fs::absolute(path, error);
    if (error) result = path;
    return result.lexically_normal();
}
std::string Key(const fs::path& path) {
    auto text = Canonical(path).u8string();
#ifdef _WIN32
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
#endif
    return text;
}
bool SamePath(const fs::path& a, const fs::path& b) { return Key(a) == Key(b); }
// True for anything in the directory under that name, including a dangling link.
bool Present(const fs::path& path) {
    std::error_code error;
    const auto status = fs::symlink_status(path, error);
    return !error && fs::exists(status);
}
uint64_t CurrentProcessId() {
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return static_cast<uint64_t>(getpid());
#endif
}
bool ProcessAlive(uint64_t pid) {
    if (!pid) return false;
#ifdef _WIN32
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (!process) return false;
    DWORD code = 0;
    const bool alive = GetExitCodeProcess(process, &code) && code == STILL_ACTIVE;
    CloseHandle(process);
    return alive;
#else
    return kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM;
#endif
}
constexpr auto kWorkspace = ".gfxrecon-d3d12-stage";
constexpr auto kWorkspaceJournal = "claim.json";

#ifdef _WIN32
struct FileHandle {
    HANDLE value;
    explicit FileHandle(HANDLE handle) : value(handle) {}
    ~FileHandle() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    FileHandle(const FileHandle&) = delete;
};
std::string FileIdentity(HANDLE handle) {
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(handle, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) return {};
    return std::to_string(info.dwVolumeSerialNumber) + ":" + std::to_string(info.nFileIndexHigh) + ":" +
           std::to_string(info.nFileIndexLow) + ":" + std::to_string(info.ftCreationTime.dwHighDateTime) + ":" +
           std::to_string(info.ftCreationTime.dwLowDateTime);
}
std::string HashOpenFile(HANDLE handle) {
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    struct Release {
        BCRYPT_ALG_HANDLE& algorithm;
        BCRYPT_HASH_HANDLE& hash;
        ~Release() { if (hash) BCryptDestroyHash(hash); if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0); }
    } release{algorithm, hash};
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0 ||
        BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) < 0) return {};
    unsigned char bytes[65536];
    for (;;) {
        DWORD count = 0;
        if (!ReadFile(handle, bytes, sizeof(bytes), &count, nullptr)) return {};
        if (!count) break;
        if (BCryptHashData(hash, bytes, count, 0) < 0) return {};
    }
    unsigned char digest[32];
    if (BCryptFinishHash(hash, digest, sizeof(digest), 0) < 0) return {};
    std::string text;
    text.reserve(sizeof(digest) * 2);
    constexpr char hex[] = "0123456789abcdef";
    for (const auto byte : digest) { text += hex[byte >> 4]; text += hex[byte & 15]; }
    return text;
}
#endif

std::string FileIdentity(const fs::path& path) {
#ifdef _WIN32
    const FileHandle file(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    return FileIdentity(file.value);
#else
    struct stat info{};
    if (lstat(path.c_str(), &info) != 0 || S_ISLNK(info.st_mode)) return {};
    return std::to_string(info.st_dev) + ":" + std::to_string(info.st_ino);
#endif
}

class TargetLock {
public:
    explicit TargetLock(const fs::path& directory) {
        const auto identity = FileIdentity(directory);
        if (identity.empty()) throw D3D12StageError("missing_directory", "Cannot identify the application directory: " + directory.u8string());
        const auto key = Sha256Text(identity);
#ifdef _WIN32
        const auto name = L"Global\\GfxReconGui.D3D12Stage." + fs::u8path(key).wstring();
        mutex_ = CreateMutexW(nullptr, FALSE, name.c_str());
        if (!mutex_) throw D3D12StageError("stage_lock_failed", "Cannot open the application directory claim: " + directory.u8string());
        const auto wait = WaitForSingleObject(mutex_, 0);
        if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED) {
            CloseHandle(mutex_);
            throw D3D12StageError("foreign_journal", "Another session is staging or restoring " + directory.u8string());
        }
#else
        const auto file = fs::temp_directory_path() / ("gfxrecon-d3d12-" + key + ".lock");
        fd_ = open(file.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd_ == -1) throw D3D12StageError("stage_lock_failed", "Cannot open the application directory claim: " + directory.u8string());
        if (flock(fd_, LOCK_EX | LOCK_NB) != 0) {
            close(fd_);
            throw D3D12StageError("foreign_journal", "Another session is staging or restoring " + directory.u8string());
        }
#endif
    }
    ~TargetLock() {
#ifdef _WIN32
        ReleaseMutex(mutex_);
        CloseHandle(mutex_);
#else
        close(fd_);
#endif
    }
    TargetLock(const TargetLock&) = delete;
private:
#ifdef _WIN32
    HANDLE mutex_ = nullptr;
#else
    int fd_ = -1;
#endif
};

Json JournalJson(const D3D12StageJournal& journal) {
    Json list = Json::array();
    for (const auto& file : journal.files)
        list.push_back({{"name", file.name}, {"sha256", file.sha256}, {"file_identity", file.identity}});
    return {{"schema", kD3D12StageSchema}, {"directory", journal.directory.u8string()}, {"files", list},
            {"owner_pid", journal.ownerPid}, {"restored", journal.restored}, {"removed", journal.removed},
            {"workspace_identity", journal.workspaceIdentity}, {"journal", journal.journalPath.u8string()},
            {"cleanup_pending", journal.cleanupPending}};
}
std::vector<std::string> Union(std::vector<std::string> values, const std::vector<std::string>& added) {
    for (const auto& name : added) if (std::find(values.begin(), values.end(), name) == values.end()) values.push_back(name);
    return values;
}
std::string Names(const std::vector<D3D12PendingFile>& files) {
    std::string text;
    for (const auto& file : files) text += (text.empty() ? "" : ", ") + file.name;
    return text;
}
struct RemovalOutcome {
    std::vector<std::string> removed, absent;
    std::vector<D3D12PendingFile> pending;
};
// Removes only files whose current digest still matches what was placed. A file
// that changed since placement is never removed. A file the application still
// holds (it can be neither read nor deleted) is retried until the timeout and
// reported as pending afterwards.
RemovalOutcome RemovePlaced(const fs::path& directory, const std::vector<D3D12StagedFile>& files, const D3D12RestoreOptions& options) {
    RemovalOutcome outcome;
    const auto timeout = options.timeout.count() > 0 ? options.timeout : std::chrono::milliseconds(0);
    // One budget for all three files, so a session's restore timeout is predictable.
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (const auto& file : files) {
        const auto path = directory / file.name;
        const auto prepared = directory / kWorkspace / file.name;
        // A failed no-replace publish can leave both the private copy and an unrelated destination.
        if (file.identity.empty() || !Present(path) ||
            (Present(prepared) && FileIdentity(path) != file.identity)) {
            outcome.absent.push_back(file.name);
            continue;
        }
        for (;;) {
            std::error_code error;
            if (fs::symlink_status(path, error).type() != fs::file_type::regular && !error) {
                outcome.pending.push_back({file.name, "is no longer a regular file"});
                break;
            }
            if (!Present(path)) { outcome.absent.push_back(file.name); break; }
#ifdef _WIN32
            const FileHandle fileToRemove(CreateFileW(path.c_str(), GENERIC_READ | DELETE,
                FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
            const auto identity = FileIdentity(fileToRemove.value);
#else
            const auto identity = FileIdentity(path);
#endif
            bool readable = false;
            try {
                if (!identity.empty() && identity != file.identity) {
                    outcome.pending.push_back({file.name, "changed or was replaced since placement"});
                    break;
                }
                if (!identity.empty()) {
#ifdef _WIN32
                    const auto digest = HashOpenFile(fileToRemove.value);
                    readable = !digest.empty();
#else
                    const auto digest = Sha256File(path);
                    readable = FileIdentity(path) == identity;
#endif
                    if (readable && digest != file.sha256) {
                        outcome.pending.push_back({file.name, "changed or was replaced since placement"});
                        break;
                    }
                }
            } catch (const std::exception&) {}
            if (readable) {
#ifdef _WIN32
                FILE_DISPOSITION_INFO remove{TRUE};
                if (SetFileInformationByHandle(fileToRemove.value, FileDispositionInfo, &remove, sizeof(remove))) {
                    outcome.removed.push_back(file.name);
                    break;
                }
#else
                const bool gone = fs::remove(path, error);
                if (!error) { (gone ? outcome.removed : outcome.absent).push_back(file.name); break; }
#endif
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                outcome.pending.push_back({file.name, "held by the application or another process"});
                break;
            }
            std::this_thread::sleep_for(options.interval);
        }
    }
    return outcome;
}
} // namespace

D3D12StageJournal ReadD3D12StageJournal(const fs::path& file) {
    D3D12StageJournal journal;
    try {
        std::ifstream input(file, std::ios::binary);
        if (!input) return journal;
        const auto document = Json::parse(input);
        if (!document.is_object() || document.value("schema", 0) != kD3D12StageSchema) return journal;
        const auto directory = document.value("directory", std::string{});
        if (directory.empty() || !document.contains("files") || !document["files"].is_array()) return journal;
        D3D12StageJournal parsed;
        parsed.directory = fs::u8path(directory);
        if (!parsed.directory.is_absolute()) return journal;
        parsed.workspaceIdentity = document.at("workspace_identity").get<std::string>();
        if (parsed.workspaceIdentity.empty()) return journal;
        parsed.cleanupPending = document.value("cleanup_pending", false);
        for (const auto& entry : document["files"]) {
            const auto name = entry.at("name").get<std::string>();
            const auto digest = entry.at("sha256").get<std::string>();
            if (!IsKnownLibrary(name) || !IsDigest(digest)) return journal;
            for (const auto& existing : parsed.files) if (existing.name == name) return journal;
            parsed.files.push_back({name, digest, entry.at("file_identity").get<std::string>()});
        }
        if (parsed.files.empty()) return journal;
        parsed.journalPath = fs::u8path(document.at("journal").get<std::string>());
        if (!parsed.journalPath.is_absolute() || parsed.journalPath.filename() != kD3D12StageJournalName) return journal;
        parsed.ownerPid = document.value("owner_pid", uint64_t{0});
        parsed.restored = document.value("restored", false);
        for (const auto& name : document.value("removed", Json::array()))
            if (name.is_string() && IsKnownLibrary(name.get<std::string>())) parsed.removed.push_back(name.get<std::string>());
        parsed.valid = true;
        return parsed;
    } catch (const std::exception&) {
        return journal;
    }
}

std::vector<D3D12PendingRestoration> FindD3D12PendingRestorations(const fs::path& sessionsRoot) {
    std::vector<D3D12PendingRestoration> result;
    std::error_code error;
    if (sessionsRoot.empty() || !fs::is_directory(sessionsRoot, error)) return result;
    auto add = [&](const fs::path& file) {
        std::error_code ignored;
        if (!fs::is_regular_file(file, ignored)) return;
        if (std::any_of(result.begin(), result.end(), [&](const auto& entry) { return SamePath(entry.journal, file); })) return;
        const auto journal = ReadD3D12StageJournal(file);
        if (!journal.valid || journal.restored) return;
        const auto workspace = journal.directory / kWorkspace;
        if (FileIdentity(workspace) != journal.workspaceIdentity) return;
        auto claim = ReadD3D12StageJournal(workspace / kWorkspaceJournal);
        if (!SamePath(journal.journalPath, file) || (claim.valid &&
            (claim.workspaceIdentity != journal.workspaceIdentity || !SamePath(claim.journalPath, file) ||
             !SamePath(claim.directory, journal.directory)))) return;
        if (!claim.valid) claim = journal;
        D3D12PendingRestoration pending;
        pending.journal = file;
        pending.directory = journal.directory;
        pending.ownerPid = claim.ownerPid;
        pending.ownerRunning = ProcessAlive(claim.ownerPid);
        pending.active = pending.ownerRunning && !claim.cleanupPending;
        for (const auto& staged : claim.files)
            if (!staged.identity.empty() && Present(journal.directory / staged.name)) pending.files.push_back(staged.name);
        std::sort(pending.files.begin(), pending.files.end());
        result.push_back(std::move(pending));
    };
    for (fs::directory_iterator it(sessionsRoot, error), end; !error && it != end; it.increment(error)) {
        if (it->is_directory(error)) add(it->path() / kD3D12StageJournalName);
        error.clear();
    }
    error.clear();
    for (fs::directory_iterator it(sessionsRoot / ".d3d12-journals", error), end; !error && it != end; it.increment(error)) {
        try {
            if (it->path().extension() != ".json") continue;
            std::ifstream in(it->path(), std::ios::binary);
            auto file = fs::u8path(Json::parse(in).get<std::string>());
            if (file.is_absolute() && file.filename() == kD3D12StageJournalName) add(file);
        } catch (const std::exception&) {}
    }
    std::sort(result.begin(), result.end(),
              [](const D3D12PendingRestoration& a, const D3D12PendingRestoration& b) { return a.journal.u8string() < b.journal.u8string(); });
    return result;
}

namespace {
D3D12RestoreResult RestoreClaim(const fs::path& journalFile, D3D12StageJournal journal,
                                const D3D12RestoreOptions& options, bool owned) {
    D3D12RestoreResult result;
    result.journal = journalFile;
    result.directory = journal.directory;
    if (journal.restored) { result.restored = true; return result; }
    const auto workspace = journal.directory / kWorkspace;
    if (!Present(workspace)) {
        // A completed cleanup may have removed the claim before updating the receipt.
        result.restored = std::none_of(journal.files.begin(), journal.files.end(), [&](const auto& file) {
            return !file.identity.empty() && FileIdentity(journal.directory / file.name) == file.identity;
        });
        if (!result.restored) result.reason = "The staging claim is missing; no libraries were removed.";
        return result;
    }
    if (FileIdentity(workspace) != journal.workspaceIdentity || !SamePath(journal.journalPath, journalFile))
        throw D3D12StageError("foreign_journal", "This journal does not own the application's staging claim.");
    const auto claimFile = workspace / kWorkspaceJournal;
    auto claim = ReadD3D12StageJournal(claimFile);
    if (claim.valid && (claim.workspaceIdentity != journal.workspaceIdentity || !SamePath(claim.journalPath, journalFile) ||
                        !SamePath(claim.directory, journal.directory)))
        throw D3D12StageError("foreign_journal", "The staging claim does not match this journal.");
    if (!claim.valid) claim = journal;
    if (!owned && !claim.cleanupPending && ProcessAlive(claim.ownerPid))
        throw D3D12StageError("active_session", "The D3D12 capture controller is still active.");

    const auto outcome = RemovePlaced(journal.directory, claim.files, options);
    result.removed = outcome.removed;
    result.pending = outcome.pending;
    claim.removed = Union(claim.removed, result.removed);
    for (auto& file : claim.files)
        if (std::find(outcome.removed.begin(), outcome.removed.end(), file.name) != outcome.removed.end() ||
            std::find(outcome.absent.begin(), outcome.absent.end(), file.name) != outcome.absent.end()) file.identity.clear();
    claim.cleanupPending = true;
    try {
        AtomicJson(claimFile, JournalJson(claim));
        AtomicJson(journalFile, JournalJson(claim));
        // Persist abandoned identities before removing the private copies that proved non-placement.
        for (const auto& file : claim.files) {
            std::error_code error;
            fs::remove(workspace / file.name, error);
            if (error) result.pending.push_back({file.name, "could not remove the private staging copy: " + error.message()});
        }
        if (result.pending.empty()) {
            fs::remove(claimFile);
            std::error_code error;
            fs::remove(workspace, error);
            if (error) {
                AtomicJson(claimFile, JournalJson(claim));
                throw std::runtime_error("Cannot remove staging claim: " + error.message());
            }
            result.restored = true;
            claim.restored = true;
            claim.cleanupPending = false;
            AtomicJson(journalFile, JournalJson(claim));
        }
    } catch (const std::exception& error) {
        result.reason = "Could not finish updating the D3D12 staging journal: " + std::string(error.what());
    }
    if (!result.restored && result.reason.empty())
        result.reason = "The application directory could not be restored: " + Names(result.pending) + " still in " +
            journal.directory.u8string() + " (journal " + journalFile.u8string() + ").";
    return result;
}
} // namespace

D3D12RestoreResult RestoreD3D12Journal(const fs::path& journalFile, const D3D12RestoreOptions& options) {
    const auto journal = ReadD3D12StageJournal(journalFile);
    if (!journal.valid) throw D3D12StageError("invalid_journal", "Not an ownership-tracked D3D12 staging journal: " + journalFile.u8string());
    if (journal.restored) {
        D3D12RestoreResult result;
        result.restored = true;
        result.journal = journalFile;
        result.directory = journal.directory;
        return result;
    }
    const TargetLock lock(journal.directory);
    return RestoreClaim(journalFile, journal, options, false);
}

fs::path D3D12RuntimeCacheDirectory() {
#ifdef _WIN32
    const auto roaming = std::getenv("APPDATA");
    if (roaming && *roaming) return fs::u8path(roaming) / "GFXReconstruct" / "dx-runtimes";
#endif
    return {};
}

D3D12Stage::D3D12Stage(D3D12StageOptions options) : options_(std::move(options)) {
    if (!options_.sessionDirectory.empty()) journal_ = fs::absolute(options_.sessionDirectory) / kD3D12StageJournalName;
}

void D3D12Stage::Begin() {
    if (options_.sessionDirectory.empty() || options_.libraryDirectory.empty() || options_.targetDirectory.empty())
        throw D3D12StageError("invalid_options", "A session directory, a capture library directory and an application directory are required.");
    std::error_code error;
    if (!fs::is_directory(options_.targetDirectory, error))
        throw D3D12StageError("missing_directory", "Application directory does not exist: " + options_.targetDirectory.u8string());
    if (!fs::is_directory(options_.libraryDirectory, error))
        throw D3D12StageError("missing_library", "D3D12 capture library directory does not exist: " + options_.libraryDirectory.u8string());
    std::vector<D3D12StagedFile> files;
    for (const auto* name : kLibraries) {
        const auto source = options_.libraryDirectory / name;
        if (!fs::is_regular_file(source, error))
            throw D3D12StageError("missing_library", "D3D12 capture library is missing: " + source.u8string());
        files.push_back({name, Sha256File(source)});
    }
    try { fs::create_directories(options_.sessionDirectory); }
    catch (const std::exception& failure) { throw D3D12StageError("session_directory", "Cannot create the session directory: " + std::string(failure.what())); }
    const auto target = Canonical(options_.targetDirectory);
    const TargetLock lock(target);
    if (Present(journal_))
        throw D3D12StageError("journal_exists", "This session directory already holds a D3D12 staging journal: " + journal_.u8string());
    const auto workspace = target / kWorkspace;
    if (Present(workspace)) {
        const auto identity = FileIdentity(workspace);
        const auto claim = identity.empty() ? D3D12StageJournal{} : ReadD3D12StageJournal(workspace / kWorkspaceJournal);
        const auto where = claim.valid && claim.workspaceIdentity == identity ? claim.journalPath.u8string() : workspace.u8string();
        throw D3D12StageError("foreign_journal", "Another or interrupted D3D12 session still claims " + target.u8string() +
                              ". Inspect its staging record at " + where);
    }
    std::string conflicts;
    for (const auto& file : files) if (Present(target / file.name)) conflicts += (conflicts.empty() ? "" : ", ") + file.name;
    if (!conflicts.empty())
        throw D3D12StageError("name_conflict", "The application directory already holds " + conflicts + ": " + target.u8string());
    D3D12StageJournal journal;
    journal.valid = true;
    journal.directory = target;
    journal.files = std::move(files);
    journal.ownerPid = CurrentProcessId();
    journal.journalPath = journal_;
    const auto claimFile = workspace / kWorkspaceJournal;
    const auto registry = options_.sessionsRoot / ".d3d12-journals";
    if (!options_.sessionsRoot.empty() && !SamePath(options_.sessionsRoot, journal_.parent_path().parent_path())) {
        fs::create_directories(registry);
        AtomicJson(registry / (Sha256Text(FileIdentity(target)) + ".json"), journal_.u8string());
    }
    if (!fs::create_directory(workspace, error))
        throw D3D12StageError("not_writable", "Cannot create the application staging directory: " +
                              workspace.u8string() + ": " + error.message());
    journal.workspaceIdentity = FileIdentity(workspace);
    try {
        if (journal.workspaceIdentity.empty()) throw std::runtime_error("Cannot identify the private staging directory");
        AtomicJson(journal_, JournalJson(journal));
        ownsJournal_ = true;
        for (auto& file : journal.files) {
            const auto prepared = workspace / file.name;
            fs::copy_file(options_.libraryDirectory / file.name, prepared, fs::copy_options::none);
            file.identity = FileIdentity(prepared);
            if (file.identity.empty() || Sha256File(prepared) != file.sha256)
                throw std::runtime_error("The prepared library does not match its source: " + prepared.u8string());
        }
        // Record file identity before exposing a name so crash recovery can distinguish identical foreign DLLs.
        AtomicJson(claimFile, JournalJson(journal));
        AtomicJson(journal_, JournalJson(journal));
        for (const auto& file : journal.files) {
            const auto prepared = workspace / file.name;
            const auto destination = target / file.name;
#ifdef _WIN32
            if (!MoveFileExW(prepared.c_str(), destination.c_str(), 0))
                throw fs::filesystem_error("Publish capture library", prepared, destination,
                                           std::error_code(GetLastError(), std::system_category()));
#else
            fs::create_hard_link(prepared, destination);
            fs::remove(prepared);
#endif
        }
    } catch (const std::exception& failure) {
        std::string message = std::string("Could not place the D3D12 capture libraries: ") + failure.what();
        if (ownsJournal_) {
            const auto result = RestoreClaim(journal_, journal, {}, true);
            if (!result.restored) message += " " + result.reason;
        } else {
            fs::remove(workspace, error);
        }
        throw D3D12StageError("place_failed", message);
    }
}

D3D12RestoreResult D3D12Stage::End(const D3D12RestoreOptions& options) {
    D3D12RestoreResult result;
    result.journal = journal_;
    result.directory = options_.targetDirectory;
    if (!ownsJournal_) { result.restored = true; return result; }
    const auto journal = ReadD3D12StageJournal(journal_);
    if (!journal.valid) throw D3D12StageError("invalid_journal", "D3D12 staging journal is missing or invalid: " + journal_.u8string());
    if (journal.restored) { result.restored = true; return result; }
    const TargetLock lock(journal.directory);
    return RestoreClaim(journal_, journal, options, true);
}
} // namespace gfx
