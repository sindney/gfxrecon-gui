#pragma once
// D3D12 capture-library staging. A session places d3d12.dll, dxgi.dll and
// d3d12_capture.dll beside the target executable, owns only what it placed, and
// journals every placement so an interrupted session can be reported and restored.
#include "analysis/capture.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

namespace gfx {
constexpr int kD3D12StageSchema = 2;
constexpr const char* kD3D12StageJournalName = "d3d12-stage.json";

// Refused before anything is placed; `code()` is stable for callers and tests.
class D3D12StageError : public std::runtime_error {
public:
    D3D12StageError(std::string code, const std::string& message)
        : std::runtime_error(message), code_(std::move(code)) {}
    const std::string& code() const { return code_; }
private:
    std::string code_;
};

struct D3D12StageOptions {
    std::filesystem::path sessionDirectory; // holds the journal
    std::filesystem::path libraryDirectory; // holds the three capture libraries
    std::filesystem::path targetDirectory;  // application directory
    // Discovery scope for doctor, even when the journal lives under a custom --out.
    std::filesystem::path sessionsRoot;
};

struct D3D12RestoreOptions {
    std::chrono::milliseconds timeout{5000};  // how long a held file is retried
    std::chrono::milliseconds interval{50};   // pause between attempts
};

struct D3D12StagedFile {
    std::string name;
    std::string sha256;
    std::string identity; // assigned to the prepared file before it is published
};

struct D3D12PendingFile {
    std::string name;
    std::string reason;
};

struct D3D12RestoreResult {
    bool restored = false;
    std::vector<std::string> removed;    // names this call removed
    std::vector<D3D12PendingFile> pending; // names that remain and were not removed
    std::string reason;                  // empty when restored
    std::filesystem::path journal, directory;
};

struct D3D12StageJournal {
    bool valid = false; // parsed and recognised as ours
    std::filesystem::path directory;
    std::vector<D3D12StagedFile> files;
    uint64_t ownerPid = 0;
    bool restored = false;
    std::vector<std::string> removed;
    std::string workspaceIdentity;
    std::filesystem::path journalPath;
    bool cleanupPending = false;
};

struct D3D12PendingRestoration {
    std::filesystem::path journal, directory;
    std::vector<std::string> files;
    uint64_t ownerPid = 0;
    bool ownerRunning = false;
    bool active = false;
};

// Never throws for unreadable or unrecognised content; `valid` is false instead.
// Only the three known library names are accepted, so a journal can never name
// a file outside its own application directory.
D3D12StageJournal ReadD3D12StageJournal(const std::filesystem::path& file);
// Discover live and pending claims, including custom-output journals registered in this settings scope.
std::vector<D3D12PendingRestoration> FindD3D12PendingRestorations(const std::filesystem::path& sessionsRoot);
// Refuses an active controller; verifies identity and digest before removing any placed file.
D3D12RestoreResult RestoreD3D12Journal(const std::filesystem::path& journal, const D3D12RestoreOptions& options = {});
// The directory the capture libraries copy the real runtime into on first use
// (%APPDATA%\GFXReconstruct\dx-runtimes); empty on hosts without it.
std::filesystem::path D3D12RuntimeCacheDirectory();

class D3D12Stage {
public:
    explicit D3D12Stage(D3D12StageOptions options);
    // Validates, journals and places the libraries; reports any incomplete rollback.
    void Begin();
    // Removes what this session placed. Safe to call more than once and when Begin
    // never ran.
    D3D12RestoreResult End(const D3D12RestoreOptions& options = {});
    const std::filesystem::path& Journal() const { return journal_; }
    const std::filesystem::path& TargetDirectory() const { return options_.targetDirectory; }
private:
    D3D12StageOptions options_;
    std::filesystem::path journal_;
    bool ownsJournal_ = false;
};
} // namespace gfx
