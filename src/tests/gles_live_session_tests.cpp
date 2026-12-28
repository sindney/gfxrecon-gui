// Device-free fake-ADB checks for shared GLES live session validation, capability discovery and the
// paged observed-draw inventory (OpenSpec add-android-gles-live-inspection-gui, tasks 1.1 and 2.1).
//
// Nothing here touches a device, an external service or a real agent. The fake transport answers the
// same ADB commands the shared backend issues, and the fake agent parses every request with the same
// gles_live_rules.hpp the shipped agent compiles, so a host that sends a malformed or mixed request
// (for example a page cursor combined with a new sample) fails here instead of on a device.
#include "capture/gles_capture.h"
#include "core/artifacts.h"
#include "core/gles_capability.h"
#include "../../thirdparty/apitrace-android/tools/gles_live_diagnostics.hpp"
#include "../../thirdparty/apitrace-android/tools/gles_live_rules.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

namespace gfx::tests {
namespace {
constexpr const char* kPackage = "test.gles";
constexpr const char* kSerial = "phone-a";
constexpr const char* kOtherSerial = "phone-b";
constexpr const char* kPid = "4242";
constexpr const char* kJob = "live-job";
constexpr const char* kContext = "12ffdf";
constexpr uint64_t kCompletedFrames = 900;

void Require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error("GLES live session check failed: " + message);
}
std::string ReadText(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    Require(bool(input), "Cannot read " + path.u8string());
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}
std::string Hex16(uint64_t value) {
    static const char digits[] = "0123456789abcdef";
    std::string text(16, '0');
    for (int i = 15; i >= 0; --i) { text[static_cast<size_t>(i)] = digits[value & 15]; value >>= 4; }
    return text;
}
std::vector<std::string> ShellWords(const std::string& command) {
    std::vector<std::string> words;
    std::string word;
    char quote = 0;
    for (char c : command) {
        if (quote) { if (c == quote) quote = 0; else word += c; }
        else if (c == '\'' || c == '"') quote = c;
        else if (std::isspace(static_cast<unsigned char>(c))) { if (!word.empty()) { words.push_back(word); word.clear(); } }
        else word += c;
    }
    if (!word.empty()) words.push_back(word);
    return words;
}
template <class F> std::string ExpectFailure(F function, const std::string& code) {
    try { function(); }
    catch (const std::exception& error) {
        const std::string text = error.what();
        Require(text.rfind(code + ":", 0) == 0, "Expected error " + code + ", got: " + text);
        return text;
    }
    throw std::runtime_error("Expected the live session check to fail with " + code);
}

// One observed-draw inventory entry, in the agent's own row shape.
struct InventoryRow {
    unsigned program = 0;
    uint64_t digest = 0x0123456789abcdefull;
    uint64_t binds = 0, draws = 0;
    uint32_t lastFrame = 0, sampleCount = 0;
    bool retired = false, resolved = true, evicted = false, outsideCache = false, ordinaryFirstPage = true, replaced = false;
    std::string view;
    // An unresolved row has no source to hash, so the agent publishes the empty digest with a reason.
    std::string Digest() const { return resolved ? Hex16(digest) : std::string(16, '0'); }
    std::string Identity() const { return std::string(kContext) + ":" + std::to_string(program) + ":" + Digest(); }
};
InventoryRow Row(unsigned program, uint64_t binds, uint64_t draws, uint32_t lastFrame, uint32_t sampleCount) {
    InventoryRow row;
    row.program = program; row.binds = binds; row.draws = draws; row.lastFrame = lastFrame; row.sampleCount = sampleCount;
    return row;
}
// Five observed programs: one unresolved, one retired, and one that the ordinary first page omits.
std::vector<InventoryRow> DefaultRows() {
    std::vector<InventoryRow> rows{
        Row(17, 40, 40, 901, 6), Row(18, 30, 30, 900, 5), Row(19, 20, 20, 899, 4), Row(20, 10, 10, 880, 2), Row(21, 5, 5, 700, 0)};
    rows[2].resolved = false;           // source not resolved within the draw-time budget
    rows[3].retired = true;             // the application deleted the program
    rows[4].ordinaryFirstPage = false;  // outside the ordinary first page; only a drawn query reports it
    rows[4].digest = 0x00ffeeddccbb0011ull;
    return rows;
}

// What the fake application does with each request. It mirrors the agent's control handling: one
// snapshot per new query, a cursor only against the current snapshot, and explicit errors otherwise.
struct FakeLiveAgent {
    bool running = true;           // false: pidof prints nothing
    bool pidofFails = false;       // true: the pidof command itself fails
    bool reachable = true;         // false: every ADB shell command fails
    bool answers = true;           // false: the agent never publishes a status
    bool drawsIntercepted = true;  // false: paged draw coverage cannot be delivered
    int statusProtocol = kGlesLiveProtocol;
    std::string hookProfile = "full";
    std::string currentPid = kPid;
    std::string lastControl, answer;
    bool lastParseValid = false;
    unsigned pidRequests = 0, controls = 0, statusReads = 0, snapshots = 0, newQueries = 0, cursorRequests = 0;
    std::vector<InventoryRow> rows = DefaultRows();
    // The agent's single control-thread snapshot, replaced at the next new query.
    std::string snapshotId;
    unsigned snapshotLimit = 0, snapshotFrames = 0;
    bool snapshotDrawn = false, snapshotUnlisted = false;
    std::vector<InventoryRow> snapshotRows;
    // Persistent rule generation and the single generation-owned edit, as the agent tracks them.
    uint64_t generation = 3;
    std::optional<uint64_t> ownedRuleGeneration;
    Json activeRules = Json::array();
    bool highlightArmed = false;
    std::string highlightId, highlightIdentity, highlightState = "pending", highlightReason;
    std::optional<uint32_t> highlightFbo;
    // The agent's own compare-and-set, mirroring ApplyRequest: the expected generation must still be
    // current, and a generation-owned edit is admitted only while this client owns none.
    // `commitGeneration` false emulates an agent that answers without advancing its generation.
    bool commitGeneration = true;
    std::string ApplyError(const gles_live::rules::Request& request) const {
        if (request.expectedGeneration && *request.expectedGeneration != generation)
            return "The persistent rule generation has changed; refresh before editing";
        if (request.ruleEdit == "prepend" && ownedRuleGeneration)
            return "Revert the already-owned shader edit before applying another";
        if (request.ruleEdit == "revert" && (ownedRuleGeneration != request.expectedGeneration || activeRules.empty()))
            return "The current rule generation is not owned by this edit";
        return {};
    }

    Json BaseStatus(const std::string& requestId, const std::string& action, const std::string& code, const std::string& error) const {
        auto status = Json{{"schema", kGlesLiveStatusSchema}, {"protocol_version", statusProtocol}, {"request_id", requestId},
            {"action", action}, {"ok", code.empty()}, {"error_code", code}, {"error", error},
            {"generation", generation}, {"hook_profile", hookProfile},
            {"draw_counts_available", drawsIntercepted},
            {"draw_counts_reason", drawsIntercepted ? "" : "the session hook profile does not intercept draw calls"},
            {"views", {"solid", "tint", "uv", "uv_density", "program_id"}},
            {"rules", activeRules}, {"inventory_sample", nullptr},
            {"texture_override", nullptr}, {"texture_overrides", Json::array()},
            {"counters", {{"programs_seen", rows.size()}, {"inventory_entries", rows.size()}, {"binds_original", 40},
                          {"binds_replacement", 0}, {"draws_replacement", drawsIntercepted ? Json(0) : Json(nullptr)}}},
            {"last_failure", ""}, {"programs", Json::array()}, {"failures", Json::array()}};
        if (highlightArmed)
            status["highlight"] = {{"request_id", highlightId}, {"identity", highlightIdentity}, {"state", highlightState},
                {"reason", highlightReason}, {"draw_fbo", highlightFbo ? Json(*highlightFbo) : Json(nullptr)},
                {"started_monotonic_ms", 1000}, {"deadline_monotonic_ms", 8000}, {"highlighted_draws", 0}};
        return status;
    }
    Json InventoryRowJson(const InventoryRow& row) const {
        return {{"identity", row.Identity()}, {"context", kContext}, {"program", row.program},
            {"binds", row.binds}, {"draws", row.draws}, {"sample_count", row.sampleCount}, {"last_draw_frame", row.lastFrame},
            {"in_entry_cache", !row.outsideCache}, {"evicted_from_entry_cache", row.evicted}, {"retired", row.retired},
            {"ordinary_first_page", row.ordinaryFirstPage}, {"identity_resolved", row.resolved},
            {"replaced", row.replaced}, {"state", row.replaced ? "replaced" : "original"}, {"view", row.view},
            {"fragment_bytes", row.resolved ? 2634u : 0u}, {"fragment_digest", row.Digest()},
            {"preview", row.resolved ? Json("#version 310 es") : Json(nullptr)},
            {"preview_reason", row.resolved ? "" : "source not resolved within the draw-time budget"}};
    }
    Json PlainRowJson(const InventoryRow& row) const {
        return {{"identity", row.Identity()}, {"context", kContext}, {"program", row.program}, {"binds", row.binds},
            {"draws", drawsIntercepted ? Json(row.draws) : Json(nullptr)}, {"sample_count", row.sampleCount},
            {"replaced", row.replaced}, {"view", row.view}, {"state", row.replaced ? "replaced" : "original"},
            {"fragment_bytes", row.resolved ? 2634u : 0u}, {"fragment_digest", row.Digest()},
            {"preview", row.resolved ? Json("#version 310 es") : Json(nullptr)},
            {"preview_reason", row.resolved ? "" : "not resolved in this sample"}};
    }
    // Coverage is computed over every observed row, before any filter, exactly as the agent reports it.
    Json Coverage() const {
        size_t evicted = 0, outside = 0, retired = 0, unresolved = 0, omitted = 0, sampledOmitted = 0, latestOmitted = 0;
        const uint64_t currentFrame = kCompletedFrames + 1;
        for (const auto& row : rows) {
            evicted += row.evicted;
            outside += row.outsideCache;
            retired += row.retired;
            unresolved += !row.resolved;
            if (!row.ordinaryFirstPage) {
                ++omitted;
                sampledOmitted += row.sampleCount > 0;
                latestOmitted += row.lastFrame >= currentFrame - 1;
            }
        }
        return {{"drawn", rows.size()}, {"drawn_evicted", evicted}, {"drawn_outside_cache", outside}, {"retired", retired},
            {"identity_unresolved", unresolved}, {"drawn_outside_first_page", omitted},
            {"sampled_outside_first_page", sampledOmitted}, {"latest_intervals_outside_first_page", latestOmitted},
            {"completed_frames", kCompletedFrames}, {"current_frame", currentFrame},
            {"filter_drawn", snapshotDrawn}, {"filter_last_frames", snapshotFrames}, {"filter_unlisted", snapshotUnlisted}};
    }
    Json InventoryStatus(const std::string& requestId, size_t offset) const {
        auto status = BaseStatus(requestId, "list", "", "");
        const auto pageEnd = std::min(snapshotRows.size(), offset + size_t(snapshotLimit));
        status["inventory_sample"] = {{"duration_ms", 1500}, {"counted", "draws"}, {"entries", pageEnd - offset},
                                      {"truncated", pageEnd < snapshotRows.size()}};
        status["inventory_page"] = {{"snapshot", snapshotId}, {"offset", offset}, {"limit", snapshotLimit},
            {"matched", snapshotRows.size()},
            {"next_cursor", pageEnd < snapshotRows.size() ? Json(snapshotId + "." + std::to_string(pageEnd)) : Json(nullptr)}};
        status["inventory_coverage"] = Coverage();
        Json programs = Json::array();
        for (size_t i = offset; i < pageEnd; ++i) programs.push_back(InventoryRowJson(snapshotRows[i]));
        status["programs"] = std::move(programs);
        return status;
    }
    // A list without coverage filters never claims a session-wide program list: no page, no coverage,
    // and only the rows sampled during its own interval.
    Json PlainStatus(const std::string& requestId) const {
        auto status = BaseStatus(requestId, "list", "", "");
        Json programs = Json::array();
        for (const auto& row : rows)
            if (row.sampleCount > 0) programs.push_back(PlainRowJson(row));
        const auto published = std::min<size_t>(programs.size(), gles_live::kMaxPublishedEntries);
        status["inventory_sample"] = {{"duration_ms", 1500}, {"counted", drawsIntercepted ? "draws" : "binds"},
                                      {"entries", published}, {"truncated", programs.size() > published}};
        programs.erase(programs.begin() + static_cast<std::ptrdiff_t>(published), programs.end());
        status["programs"] = std::move(programs);
        return status;
    }
    std::vector<InventoryRow> Filtered() const {
        std::vector<InventoryRow> result;
        const auto firstFrame = snapshotFrames && kCompletedFrames >= snapshotFrames ? kCompletedFrames - snapshotFrames + 1 : 1;
        for (const auto& row : rows) {
            if (snapshotUnlisted && row.ordinaryFirstPage) continue;
            if (snapshotFrames && row.lastFrame < firstFrame) continue;
            if (!snapshotDrawn && !snapshotUnlisted && !snapshotFrames && row.sampleCount == 0) continue;
            result.push_back(row);
        }
        return result;
    }
    // The agent's cursor contract: "<snapshot>.<offset>", offset strictly inside the snapshot and a
    // whole number of pages in. Anything else is expired rather than silently re-sampled.
    bool ParseCursor(const std::string& cursor, size_t& offset) const {
        const auto prefix = snapshotId + ".";
        if (snapshotId.empty() || snapshotLimit == 0 || cursor.size() <= prefix.size() ||
            cursor.compare(0, prefix.size(), prefix) != 0) return false;
        const auto digits = cursor.substr(prefix.size());
        if (digits.find_first_not_of("0123456789") != std::string::npos) return false;
        offset = static_cast<size_t>(std::strtoull(digits.c_str(), nullptr, 10));
        return offset && offset < snapshotRows.size() && offset % snapshotLimit == 0;
    }
    void HandleControl(const std::string& text) {
        std::string id;
        gles_live::rules::Field(text, "request_id", id);
        const auto request = gles_live::rules::Parse(text, kGlesLiveControlSchema, kGlesLiveProtocol);
        lastParseValid = request.valid;
        if (!request.valid) {
            answer = BaseStatus(id, request.action, request.errorCode, request.error).dump();
            return;
        }
        if (request.action == "status") { answer = BaseStatus(id, "status", "", "").dump(); return; }
        if (request.action == "program-id-overlay") {
            const auto wire = Json::parse(text);
            if (wire.contains("expected_lease_epoch") && wire.at("expected_lease_epoch") != 17) {
                answer = BaseStatus(id, request.action, "program_id_conflict", "Temporary lease has ended").dump();
            } else {
                auto status = BaseStatus(id, request.action, "", "");
                status["program_id_overlay"] = {{"owned", true}, {"lease_epoch", 17},
                    {"state", wire.at("assignments").empty() ? "released" : "active"}, {"assignments", wire.at("assignments")}};
                answer = status.dump();
            }
            return;
        }
        if (request.action == "highlight" || request.action == "program-id-flash") {
            // Full draw interception is the agent's own precondition; the host gates on the journal first.
            if (!drawsIntercepted || hookProfile != "full") {
                answer = BaseStatus(id, request.action, "highlight_unavailable", "Temporary highlights require full draw interception").dump();
                return;
            }
            const bool busy = highlightArmed;
            if (!busy) {
                highlightArmed = true;
                highlightId = id;
                highlightIdentity = request.programTarget.identity;
                highlightFbo = request.programTarget.drawFbo;
                highlightState = "pending";
                highlightReason.clear();
            }
            answer = BaseStatus(id, request.action, busy ? "highlight_busy" : "", busy ? "Another highlight is pending or active" : "").dump();
            return;
        }
        if (request.action == "apply" || request.action == "clear") {
            const auto error = ApplyError(request);
            if (!error.empty()) { answer = BaseStatus(id, request.action, "rule_conflict", error).dump(); return; }
            Json next = Json::array();
            if (request.action == "apply") {
                const auto sent = Json::parse(text).at("rules");
                if (request.ruleEdit == "prepend") {
                    for (const auto& rule : sent) next.push_back(rule);
                    for (const auto& rule : activeRules) next.push_back(rule);
                } else if (request.ruleEdit == "revert") {
                    for (size_t i = 1; i < activeRules.size(); ++i) next.push_back(activeRules[i]);
                } else next = sent;
            }
            activeRules = std::move(next);
            if (commitGeneration) ++generation;
            ownedRuleGeneration = request.ruleEdit == "prepend" ? std::optional<uint64_t>(generation) : std::nullopt;
            highlightArmed = false; // a persistent rule mutation invalidates any pulse
            answer = BaseStatus(id, request.action, "", "").dump();
            return;
        }
        if (request.action != "list") throw std::runtime_error("Unexpected fake-agent action: " + request.action);
        if (!request.inventoryCursor.empty()) {
            ++cursorRequests;
            size_t offset = 0;
            answer = (ParseCursor(request.inventoryCursor, offset)
                          ? InventoryStatus(id, offset)
                          : BaseStatus(id, "list", "inventory_cursor_expired",
                                       "Start a new live-list query to obtain a current cursor")).dump();
            return;
        }
        const bool filtered = request.inventoryDrawn || request.inventoryUnlisted || request.inventoryFrames || request.inventoryLimit;
        if (!drawsIntercepted && filtered) {
            answer = BaseStatus(id, "list", "inventory_unavailable",
                                "Paged draw coverage requires the full hook profile or --draw-counts").dump();
            return;
        }
        if (!filtered) { answer = PlainStatus(id).dump(); return; }
        ++newQueries;
        snapshotId = "snap" + std::to_string(++snapshots);
        snapshotLimit = request.inventoryLimit ? request.inventoryLimit : unsigned(gles_live::kMaxInventoryEntries);
        snapshotDrawn = request.inventoryDrawn;
        snapshotUnlisted = request.inventoryUnlisted;
        snapshotFrames = request.inventoryFrames;
        snapshotRows = Filtered();
        answer = InventoryStatus(id, 0).dump();
    }
};

// What the session journal advertises. Each capability is independent so the GUI can gate on it.
struct AgentIdentity {
    int protocol = kGlesLiveProtocol;
    int inventoryCoverage = gles_live::kInventoryCoverageProtocolVersion;
    int programInspection = gles_live::kProgramInspectionProtocolVersion;
    int textureInspection = gles_live::kTextureInspectionProtocolVersion;
    int textureReplacement = 0;
    bool overlay = false, flash = false;
    int evidence = 0;
    bool drawFbo = true, uvChecker = true, uvAutoScale = true, inheritInputs = true, conditionalRules = true, highlight = true;
    Json Value() const {
        return {{"schema", kGlesAgentSchema}, {"backend", kGlesBackend}, {"api", kGlesApi},
            {"serializer_version", kGlesSerializerVersion}, {"abi", "arm64-v8a"}, {"trace_version", kGlesTraceVersion},
            {"agent_version", "1"}, {"binary_sha256", std::string(64, 'a')},
            {"live_shader_diagnostics_protocol", protocol},
            {"live_inventory_coverage_protocol", inventoryCoverage},
            {"live_program_inspection_protocol", programInspection},
            {"live_texture_inspection_protocol", textureInspection},
            {"live_texture_replacement_protocol", textureReplacement},
            {"live_draw_fbo", drawFbo}, {"live_uv_density_pattern", uvChecker ? "checkerboard" : "heatmap"},
            {"live_uv_density_auto_scale", uvAutoScale}, {"live_inherit_fragment_inputs", inheritInputs},
            {"live_conditional_rules", conditionalRules}, {"live_highlight", highlight},
            {"live_program_id_overlay", overlay}, {"live_program_id_flash", flash},
            {"live_replacement_evidence_protocol", evidence}};
    }
};

struct Fixture {
    std::filesystem::path job, journal;
    FakeLiveAgent agent;
    AgentIdentity identity;
    std::string serial = kSerial, package = kPackage, pid = kPid, jobId = kJob;
    std::string mode = "session", cleanupState = "session_ready", hookProfile = "full";
    bool restored = false, liveDiagnostics = true;
    std::atomic_bool cancel{false};
    AdbConnection adb;

    explicit Fixture(const std::filesystem::path& root)
        : job(root / "job-live-job"), journal(job / "device-journal.json"),
          adb{"fake-adb", kSerial, &cancel, [this](const ProcessRequest& request, const std::atomic_bool*) {
              return Transport(request);
          }} {
        std::filesystem::remove_all(job);
        std::filesystem::create_directories(job);
        WriteJournal();
    }
    std::string RemoteDir() const { return "files/gles-" + jobId; }
    Json Journal() const {
        return {{"schema", kGlesJournalSchema}, {"serial", serial}, {"package", package}, {"job_id", jobId},
            {"mode", mode}, {"cleanup_state", cleanupState}, {"restored", restored}, {"pid", pid},
            {"previous_debug_app", nullptr}, {"owned_paths", Json::array()}, {"forward_port", 0}, {"captures", Json::array()},
            {"hook_profile", hookProfile}, {"live_diagnostics", liveDiagnostics}, {"agent_identity", identity.Value()}};
    }
    void WriteJournal() {
        AtomicJson(journal, Journal());
        agent.hookProfile = hookProfile;
        agent.drawsIntercepted = hookProfile == "full";
    }
    GlesLiveDiagnosticsOptions Options() const {
        GlesLiveDiagnosticsOptions options;
        options.session = job;
        options.timeout = std::chrono::seconds(2);
        options.ackTimeout = std::chrono::seconds(1);
        return options;
    }
    ProcessResult Transport(const ProcessRequest& request) {
        const auto& type = request.arguments.at(2);
        const auto words = ShellWords(request.arguments.at(3));
        if (type != "shell") throw std::runtime_error("Unexpected fake-device command: " + type + " " + request.arguments.at(3));
        if (words.at(0) == "pidof") {
            ++agent.pidRequests;
            if (!agent.reachable || agent.pidofFails) return ProcessResult{1, ""};
            return agent.running ? ProcessResult{0, agent.currentPid + "\n"} : ProcessResult{0, ""};
        }
        if (words.at(0) == "true") return agent.reachable ? ProcessResult{0, ""} : ProcessResult{1, ""};
        if (words.size() > 4 && words[0] == "run-as" && words[2] == "sh" && words[3] == "-c") {
            Require(words[1] == package, "the host addressed the session's own package");
            const auto& script = words.at(4);
            if (script.rfind("printf ", 0) == 0 && script.find("diag-control.json") != std::string::npos) {
                const auto arguments = ShellWords(script);
                Require(arguments.size() > 2 && arguments[1] == "%s", "the control write uses a fixed printf format");
                Require(script.find(RemoteDir() + "/diag-control.json.tmp") != std::string::npos && script.find("mv ") != std::string::npos,
                        "the control file is written atomically in the session's job directory");
                agent.lastControl = arguments[2];
                ++agent.controls;
                agent.HandleControl(agent.lastControl);
                return ProcessResult{0, ""};
            }
            if (script.find("cat ") != std::string::npos && script.find("diag-status.json") != std::string::npos) {
                ++agent.statusReads;
                if (!agent.answers) return ProcessResult{0, ""};
                Require(!agent.answer.empty(), "the agent was read before any request was written");
                return ProcessResult{0, agent.answer};
            }
        }
        throw std::runtime_error("Unexpected fake-device shell command: " + request.arguments.at(3));
    }
};

// ---- Task 1.1: explicit device selection, closed journals, changed PID, missing capabilities -----------
void RunSessionDiscovery(const std::filesystem::path& root) {
    {
        Fixture f(root);
        const auto info = ReadGlesLiveSession(f.job);
        Require(info.journal == f.journal && info.serial == kSerial && info.package == kPackage && info.pid == kPid && info.jobId == kJob,
                "the shared reader resolves the journal, device, package, PID and job from a session directory");
        const auto viaFile = ReadGlesLiveSession(f.journal);
        Require(viaFile.serial == info.serial && viaFile.jobId == info.jobId && viaFile.pid == info.pid,
                "a device-journal.json path resolves the same session as its directory");
        Require(f.agent.pidRequests == 0 && f.agent.controls == 0, "reading a session never contacts a device");

        const auto validated = ValidateGlesLiveSession(f.adb, f.job);
        Require(validated.serial == kSerial && validated.package == kPackage && f.agent.pidRequests == 1 && f.agent.controls == 0,
                "validation confirms the running process on the journal's own device and writes no request");

        // The device comes from the journal; a connection for another device is refused without contact.
        const AdbConnection other{"fake-adb", kOtherSerial, nullptr, [](const ProcessRequest&, const std::atomic_bool*) -> ProcessResult {
            throw std::runtime_error("the wrong device must not be contacted");
        }};
        ExpectFailure([&] { ValidateGlesLiveSession(other, f.job); }, "wrong_device");
        ExpectFailure([&] { GlesLiveDiagnostics(other, f.Options(), "list"); }, "wrong_device");
        const AdbConnection unpinned{"fake-adb", "", nullptr, [](const ProcessRequest&, const std::atomic_bool*) -> ProcessResult {
            throw std::runtime_error("an unpinned connection must not be contacted");
        }};
        ExpectFailure([&] { ValidateGlesLiveSession(unpinned, f.job); }, "wrong_device");
        Require(f.agent.pidRequests == 1 && f.agent.controls == 0, "a mismatched connection never reached this device");
    }
    {
        // A journal that names another device is still readable, so the caller can select it explicitly.
        Fixture f(root);
        f.serial = kOtherSerial;
        f.WriteJournal();
        Require(ReadGlesLiveSession(f.job).serial == kOtherSerial, "the journal's own device is reported for explicit selection");
        ExpectFailure([&] { ValidateGlesLiveSession(f.adb, f.job); }, "wrong_device");
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, f.Options(), "list"); }, "wrong_device");
        Require(f.agent.pidRequests == 0 && f.agent.controls == 0, "a session belonging to another device never contacts this one");
    }
    {
        Fixture f(root);
        f.restored = true;
        f.cleanupState = "restored";
        f.WriteJournal();
        ExpectFailure([&] { ReadGlesLiveSession(f.job); }, "no_session");
        ExpectFailure([&] { ValidateGlesLiveSession(f.adb, f.job); }, "no_session");
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, f.Options(), "list"); }, "no_session");
        Require(f.agent.pidRequests == 0 && f.agent.controls == 0, "a closed session is refused before the device is contacted");

        f.restored = false;
        f.cleanupState = "session_ready";
        f.mode = "oneshot";
        f.WriteJournal();
        ExpectFailure([&] { ReadGlesLiveSession(f.job); }, "no_session");
        f.mode = "session";
        f.cleanupState = "staged";
        f.WriteJournal();
        ExpectFailure([&] { ReadGlesLiveSession(f.job); }, "no_session");
        f.cleanupState = "history_consumed";
        f.WriteJournal();
        Require(ReadGlesLiveSession(f.job).jobId == kJob, "a session whose history was consumed is still open for live inspection");

        ExpectFailure([&] { ReadGlesLiveSession(root / "absent-session"); }, "no_session");
        ExpectFailure([&] { ReadGlesLiveSession(root / "absent-session" / "device-journal.json"); }, "no_session");

        f.cleanupState = "session_ready";
        f.WriteJournal();
        auto value = f.Journal();
        value["schema"] = kGlesJournalSchema - 1;
        AtomicJson(f.journal, value);
        ExpectFailure([&] { ReadGlesLiveSession(f.job); }, "invalid_json");
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, f.Options(), "list"); }, "invalid_json");

        // A journal whose identity fields could escape the remote job directory never reaches a device command.
        const auto invalid = [&](const char* key, const Json& replacement) {
            auto mutated = f.Journal();
            mutated[key] = replacement;
            AtomicJson(f.journal, mutated);
            ExpectFailure([&] { ReadGlesLiveSession(f.job); }, "invalid_json");
        };
        invalid("package", "test.gles/../other");
        invalid("job_id", "live job");
        invalid("job_id", "");
        invalid("pid", "42x");
        invalid("pid", "");
        invalid("serial", "");
        Require(f.agent.pidRequests == 0 && f.agent.controls == 0, "an invalid journal never contacts a device");
    }
    {
        Fixture f(root);
        f.agent.currentPid = "9999";
        ExpectFailure([&] { ValidateGlesLiveSession(f.adb, f.job); }, "app_not_running");
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, f.Options(), "status"); }, "app_not_running");
        Require(f.agent.controls == 0, "a restarted application is detected before any request is written");

        f.agent.currentPid = kPid;
        f.agent.running = false;
        ExpectFailure([&] { ValidateGlesLiveSession(f.adb, f.job); }, "app_not_running");
        Require(f.agent.controls == 0, "an exited application is detected before any request is written");

        f.agent.running = true;
        f.agent.pidofFails = true; // the device answers, but pidof itself fails
        ExpectFailure([&] { ValidateGlesLiveSession(f.adb, f.job); }, "app_not_running");
        Require(f.agent.controls == 0, "an unanswerable pidof on a reachable device is not a disconnection");

        f.agent.reachable = false;
        ExpectFailure([&] { ValidateGlesLiveSession(f.adb, f.job); }, "device_disconnected");
        Require(f.agent.controls == 0, "an unreachable device writes no request");
    }
    {
        Fixture f(root);
        f.liveDiagnostics = false;
        f.WriteJournal();
        ExpectFailure([&] { ReadGlesLiveSession(f.job); }, "missing_capability");
        ExpectFailure([&] { ValidateGlesLiveSession(f.adb, f.job); }, "missing_capability");
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, f.Options(), "list"); }, "missing_capability");

        f.liveDiagnostics = true;
        for (const int protocol : {0, 1, kGlesLiveProtocol + 1}) {
            f.identity.protocol = protocol;
            f.WriteJournal();
            ExpectFailure([&] { ReadGlesLiveSession(f.job); }, "missing_capability");
            ExpectFailure([&] { GlesLiveDiagnostics(f.adb, f.Options(), "list"); }, "missing_capability");
        }
        auto withoutIdentity = f.Journal();
        withoutIdentity.erase("agent_identity");
        AtomicJson(f.journal, withoutIdentity);
        ExpectFailure([&] { ReadGlesLiveSession(f.job); }, "missing_capability");
        Require(f.agent.pidRequests == 0 && f.agent.controls == 0, "no version mismatch reaches the device");

        // An agent that answers with another status version is a capability problem, not a rejection.
        f.identity.protocol = kGlesLiveProtocol;
        f.WriteJournal();
        f.agent.statusProtocol = kGlesLiveProtocol - 1;
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, f.Options(), "list"); }, "missing_capability");
        Require(f.agent.controls == 1, "the unsupported status was reported for the one request that was written");
    }
}

void RunCapabilityDiscovery(const std::filesystem::path& root) {
    {
        Fixture f(root);
        const auto info = ReadGlesLiveSession(f.job);
        Require(info.observedDraws && info.programInspection && info.textureInspection && info.uvChecker &&
                info.conditionalRules && info.highlight && info.drawFbo,
                "a current agent on a full profile advertises every live capability");
        Require(info.agent.value("live_shader_diagnostics_protocol", 0) == kGlesLiveProtocol,
                "the raw agent manifest stays available for callers that need more than the flags");
        Require(f.agent.pidRequests == 0, "capability discovery reads the journal only");
    }
    {
        Fixture f(root);
        f.hookProfile = "live";
        f.WriteJournal();
        const auto info = ReadGlesLiveSession(f.job);
        Require(!info.observedDraws && !info.highlight, "a bind-only live profile claims neither paged draw coverage nor highlighting");
        Require(info.programInspection && info.textureInspection, "read-only program and texture inspection stay available");
    }
    {
        Fixture f(root);
        f.identity.inventoryCoverage = 0;
        f.WriteJournal();
        Require(!ReadGlesLiveSession(f.job).observedDraws, "an agent without the coverage protocol does not claim a complete program list");

        f.identity.inventoryCoverage = gles_live::kInventoryCoverageProtocolVersion;
        f.identity.programInspection = 0;
        f.identity.textureInspection = 0;
        f.identity.uvChecker = false;
        f.identity.conditionalRules = false;
        f.identity.highlight = false;
        f.identity.drawFbo = false;
        f.WriteJournal();
        const auto info = ReadGlesLiveSession(f.job);
        Require(info.observedDraws && !info.programInspection && !info.textureInspection && !info.uvChecker &&
                !info.conditionalRules && !info.highlight && !info.drawFbo,
                "each advertised capability is reported independently of the others");
    }
}

// ---- Task 2.1: multi-page snapshot, expired cursor, unsupported coverage profile ------------------------
void RunInventoryPaging(const std::filesystem::path& root) {
    Fixture f(root);
    auto first = f.Options();
    first.inventoryDrawn = true;
    first.inventoryLimit = 2;
    const auto page1 = GlesLiveDiagnostics(f.adb, first, "list");
    Require(f.agent.lastParseValid, "the agent's own parser accepts a new snapshot query");
    const auto& firstPage = page1.status.at("inventory_page");
    Require(page1.action == "list" && firstPage.at("snapshot") == "snap1" && firstPage.at("offset") == 0 &&
            firstPage.at("limit") == 2 && firstPage.at("matched") == 5 && firstPage.at("next_cursor") == "snap1.2" &&
            page1.status.at("inventory_sample").at("entries") == 2 && page1.status.at("inventory_sample").at("truncated") == true,
            "the first page names its snapshot, offset, limit, match count, entry count and next cursor");
    const auto control = Json::parse(f.agent.lastControl);
    Require(control.at("action") == "list" && control.value("inventory_drawn", false) && control.at("inventory_limit") == 2 &&
            !control.contains("inventory_cursor") && !control.contains("inventory_unlisted") && !control.contains("inventory_frames"),
            "a new snapshot query sends its filters and no cursor");

    const auto coverage = page1.status.at("inventory_coverage");
    Require(coverage.at("drawn") == 5 && coverage.at("retired") == 1 && coverage.at("identity_unresolved") == 1 &&
            coverage.at("drawn_outside_first_page") == 1 && coverage.at("completed_frames") == kCompletedFrames &&
            coverage.at("current_frame") == kCompletedFrames + 1 && coverage.at("filter_drawn") == true &&
            coverage.at("filter_last_frames") == 0 && coverage.at("filter_unlisted") == false,
            "the coverage summary reaches the caller unchanged, so completeness can be shown");

    std::vector<Json> rows(page1.status.at("programs").begin(), page1.status.at("programs").end());
    std::string cursor = firstPage.at("next_cursor").get<std::string>();
    size_t pages = 1;
    for (;;) {
        auto next = f.Options();
        next.inventoryCursor = cursor;
        const auto page = GlesLiveDiagnostics(f.adb, next, "list");
        ++pages;
        Require(pages <= 8, "paging terminates");
        Require(f.agent.lastParseValid, "a cursor page is accepted by the agent's own parser");
        Require(page.status.at("inventory_page").at("snapshot") == firstPage.at("snapshot"), "following a cursor keeps one snapshot");
        Require(page.status.at("inventory_page").at("offset") == rows.size(), "each page continues at the previous offset");
        Require(page.status.at("inventory_coverage") == coverage, "every page of a snapshot reports the same coverage");
        const auto request = Json::parse(f.agent.lastControl);
        Require(request.contains("inventory_cursor") && !request.contains("inventory_drawn") && !request.contains("inventory_limit") &&
                !request.contains("inventory_unlisted") && !request.contains("inventory_frames"),
                "a cursor page carries the cursor alone; a cursor mixed with a new sample is not a page request");
        for (const auto& row : page.status.at("programs")) rows.push_back(row);
        const auto following = page.status.at("inventory_page").at("next_cursor");
        if (following.is_null()) break;
        cursor = following.get<std::string>();
    }
    Require(pages == 3 && rows.size() == 5, "the whole snapshot is reachable through three pages of two");
    Require(f.agent.newQueries == 1 && f.agent.controls == 3, "paging never starts a fresh sample and writes one request per page");
    Require(rows[0].at("identity") == "12ffdf:17:0123456789abcdef" && rows[4].at("identity") == "12ffdf:21:00ffeeddccbb0011",
            "session-wide coverage reports programs the ordinary first page omits");
    Require(rows[2].at("identity_resolved") == false && rows[2].at("preview").is_null() &&
            rows[2].at("preview_reason") == "source not resolved within the draw-time budget",
            "an unresolved row keeps its reason instead of an empty program");
    Require(rows[3].at("retired") == true && rows[3].at("identity_resolved") == true,
            "a retired row stays in the inventory as a non-interactive entry");

    // A recent-draw window is a separate snapshot with its own match count.
    auto recent = f.Options();
    recent.inventoryDrawn = true;
    recent.inventoryFrames = 30;
    recent.inventoryLimit = 2;
    const auto windowed = GlesLiveDiagnostics(f.adb, recent, "list");
    Require(windowed.status.at("inventory_page").at("matched") == 4 &&
            windowed.status.at("inventory_coverage").at("filter_last_frames") == 30 &&
            windowed.status.at("inventory_page").at("snapshot") != firstPage.at("snapshot"),
            "a recent-draw window is a new snapshot with its own match count");

    // Coverage describes every observed program, so no filter may change its observed totals. Only the
    // echoed filter fields differ between these queries.
    auto unlisted = f.Options();
    unlisted.inventoryUnlisted = true;
    const auto hidden = GlesLiveDiagnostics(f.adb, unlisted, "list");
    for (const char* key : {"drawn", "drawn_evicted", "drawn_outside_cache", "retired", "identity_unresolved",
                            "drawn_outside_first_page", "sampled_outside_first_page",
                            "latest_intervals_outside_first_page", "completed_frames", "current_frame"}) {
        Require(coverage.at(key) == windowed.status.at("inventory_coverage").at(key) &&
                coverage.at(key) == hidden.status.at("inventory_coverage").at(key),
                std::string("coverage field '") + key + "' is computed over every observed program, not the filtered page");
    }
    Require(coverage.at("filter_last_frames") == 0 && windowed.status.at("inventory_coverage").at("filter_last_frames") == 30 &&
            coverage.at("filter_unlisted") == false && hidden.status.at("inventory_coverage").at("filter_unlisted") == true,
            "only the echoed filter fields differ between coverage summaries");
    Require(hidden.status.at("inventory_page").at("matched") == 1 && hidden.status.at("programs").size() == 1 &&
            hidden.status.at("programs")[0].at("ordinary_first_page") == false,
            "an unlisted query returns exactly the rows outside the ordinary first page");
    Require(f.agent.newQueries == 3, "each filtered list is its own snapshot");

    // A cursor from a superseded snapshot is reported, never silently replaced by a fresh sample.
    const auto controls = f.agent.controls;
    for (const char* stale : {"snap1.2", "snap1.4", "snap2.2", "other.2", "snap3."}) {
        auto options = f.Options();
        options.inventoryCursor = stale;
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, options, "list"); }, "inventory_cursor_expired");
    }
    Require(f.agent.newQueries == 3 && f.agent.controls == controls + 5,
            "an expired cursor is reported for its own request without starting a new snapshot");

    // An expired cursor is recoverable: an explicit new query restarts paging.
    auto restart = f.Options();
    restart.inventoryDrawn = true;
    restart.inventoryLimit = 2;
    const auto fresh = GlesLiveDiagnostics(f.adb, restart, "list");
    Require(fresh.status.at("inventory_page").at("snapshot") == "snap4" && fresh.status.at("inventory_page").at("offset") == 0 &&
            fresh.status.at("inventory_page").at("next_cursor") == "snap4.2",
            "an explicit new query restarts the snapshot after an expired cursor");
    Require(f.agent.lastParseValid && f.agent.newQueries == 4, "restarting is an ordinary new snapshot query");

    // Offsets inside the live snapshot that are not a whole page, out of range, or malformed also expire.
    const auto restarted = f.agent.controls;
    for (const char* malformed : {"snap4.0", "snap4.3", "snap4.5", "snap4.6", "snap4.2x", "snap4.-2"}) {
        auto options = f.Options();
        options.inventoryCursor = malformed;
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, options, "list"); }, "inventory_cursor_expired");
    }
    Require(f.agent.newQueries == 4 && f.agent.controls == restarted + 6,
            "a malformed cursor never re-samples and never advances the snapshot");
    auto valid = f.Options();
    valid.inventoryCursor = "snap4.4";
    const auto lastPage = GlesLiveDiagnostics(f.adb, valid, "list");
    Require(lastPage.status.at("inventory_page").at("offset") == 4 && lastPage.status.at("programs").size() == 1 &&
            lastPage.status.at("inventory_page").at("next_cursor").is_null(),
            "the final page of the restarted snapshot is still reachable");

    // Following a cursor must not be combined with a new sample; the agent rejects the mixture.
    auto mixed = f.Options();
    mixed.inventoryCursor = "snap4.2";
    mixed.inventoryDrawn = true;
    ExpectFailure([&] { GlesLiveDiagnostics(f.adb, mixed, "list"); }, "invalid_request");
    Require(!f.agent.lastParseValid && f.agent.newQueries == 4, "a cursor combined with a new sample is rejected by the agent's parser");
    auto oversize = f.Options();
    oversize.inventoryDrawn = true;
    oversize.inventoryLimit = 513; // the agent bounds a page at 512 entries
    ExpectFailure([&] { GlesLiveDiagnostics(f.adb, oversize, "list"); }, "invalid_request");
    Require(!f.agent.lastParseValid && f.agent.newQueries == 4, "an unbounded page size is rejected before any snapshot is taken");
}

void RunCoverageRefusals(const std::filesystem::path& root) {
    {
        // A bind-only session cannot page observed draws and must not claim a complete program list.
        Fixture f(root);
        f.hookProfile = "live";
        f.WriteJournal();
        Require(!ReadGlesLiveSession(f.job).observedDraws, "a bind-only session does not advertise paged draw coverage");
        Require(!ReadGlesLiveSession(f.job).highlight, "a bind-only session does not advertise highlighting");

        // The shared API is the gate the GUI reads. A caller that ignores it still gets an explicit
        // refusal from the agent instead of a silently incomplete list.
        auto coverage = f.Options();
        coverage.inventoryDrawn = true;
        coverage.inventoryLimit = 2;
        const auto message = ExpectFailure([&] { GlesLiveDiagnostics(f.adb, coverage, "list"); }, "inventory_unavailable");
        Require(message.find("--draw-counts") != std::string::npos, "the agent's own explanation reaches the caller");
        Require(f.agent.newQueries == 0, "an unsupported coverage profile never produces a snapshot");
        auto cursor = f.Options();
        cursor.inventoryCursor = "snap1.2";
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, cursor, "list"); }, "inventory_cursor_expired");
        Require(f.agent.newQueries == 0, "no snapshot exists, so no cursor can be followed");

        const auto plain = GlesLiveDiagnostics(f.adb, f.Options(), "list");
        Require(plain.status.value("draw_counts_available", true) == false && !plain.status.contains("inventory_page") &&
                !plain.status.contains("inventory_coverage") && plain.status.at("inventory_sample").at("counted") == "binds" &&
                plain.status.at("programs")[0].at("draws").is_null(),
                "an unfiltered list on a bind-only session reports no paged coverage and no draw counts");
        Require(plain.status.at("programs").size() == 4 && plain.status.at("inventory_sample").at("entries") == 4,
                "the unfiltered list publishes only the rows sampled in its interval");
    }
    {
        // A full profile whose agent predates the coverage protocol is refused for the same reason.
        Fixture f(root);
        f.identity.inventoryCoverage = 0;
        f.WriteJournal();
        Require(!ReadGlesLiveSession(f.job).observedDraws, "a full profile without the coverage protocol does not advertise paged coverage");
        auto coverage = f.Options();
        coverage.inventoryDrawn = true;
        coverage.inventoryLimit = 64;
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, coverage, "list"); }, "missing_capability");
        auto unlisted = f.Options();
        unlisted.inventoryUnlisted = true;
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, unlisted, "list"); }, "missing_capability");
        auto frames = f.Options();
        frames.inventoryFrames = 60;
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, frames, "list"); }, "missing_capability");
        auto cursor = f.Options();
        cursor.inventoryCursor = "snap1.2";
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, cursor, "list"); }, "missing_capability");
        Require(f.agent.pidRequests == 0 && f.agent.controls == 0, "an older agent cannot silently ignore an inventory filter");
    }
    {
        // The journal advertises coverage, but the running agent cannot deliver it.
        Fixture f(root);
        Require(ReadGlesLiveSession(f.job).observedDraws, "the session advertises paged draw coverage");
        f.agent.drawsIntercepted = false;
        auto coverage = f.Options();
        coverage.inventoryDrawn = true;
        coverage.inventoryLimit = 2;
        const auto message = ExpectFailure([&] { GlesLiveDiagnostics(f.adb, coverage, "list"); }, "inventory_unavailable");
        Require(message.find("--draw-counts") != std::string::npos, "the agent's own explanation reaches the caller");
        Require(f.agent.controls == 1 && f.agent.newQueries == 0, "an unavailable coverage profile is reported, not retried");
        // A page cursor on the same session is refused with the same explicit reason.
        auto cursor = f.Options();
        cursor.inventoryCursor = "snap1.2";
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, cursor, "list"); }, "inventory_cursor_expired");
        Require(f.agent.newQueries == 0, "no snapshot exists, so no cursor can be followed");
    }
    {
        // An agent that never publishes a status leaves the query unresolved rather than reporting a page.
        Fixture f(root);
        f.agent.answers = false;
        auto options = f.Options();
        options.inventoryDrawn = true;
        options.inventoryLimit = 2;
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, options, "list"); }, "agent_unresponsive");
        Require(f.agent.controls == 1 && f.agent.statusReads > 0, "the unanswered request was written and polled");
    }
}

// ---- Generation-gated apply: expected_generation wire, missing capability, rule_conflict ---------------
// The agent's compare-and-set itself needs real-device verification; these checks cover the host's
// wire, its capability gate and its propagation of the agent's refusal.
void RunGenerationGatedApply(const std::filesystem::path& root) {
    {
        Fixture f(root);
        const auto info = ReadGlesLiveSession(f.job);
        Require(info.conditionalRules, "a current agent advertises generation-checked rule updates");

        // Unconditional CLI-style apply: no expected_generation and no rule_edit on the wire.
        GlesLiveRule solid;
        solid.view = "solid"; solid.match = "out_Target0";
        auto plain = f.Options();
        plain.rules.push_back(solid);
        const auto applied = GlesLiveDiagnostics(f.adb, plain, "apply");
        const auto unconditional = Json::parse(f.agent.lastControl);
        Require(unconditional.at("action") == "apply" && !unconditional.contains("expected_generation") &&
                !unconditional.contains("rule_edit"),
                "an unconditional apply omits expected_generation and rule_edit entirely");
        Require(applied.status.at("rules").size() == 1 && f.agent.generation == 4 && !f.agent.ownedRuleGeneration,
                "an unconditional apply commits its rules and advances the generation without claiming ownership");

        // A generation-checked prepend carries both fields and is acknowledged at generation+1.
        GlesLiveRule owned;
        owned.view = "solid"; owned.identity = "12ffdf:17:0123456789abcdef";
        auto prepend = f.Options();
        prepend.rules.push_back(owned);
        prepend.expectedGeneration = f.agent.generation;
        prepend.ruleEdit = "prepend";
        const auto committed = GlesLiveDiagnostics(f.adb, prepend, "apply");
        const auto wire = Json::parse(f.agent.lastControl);
        Require(wire.at("expected_generation") == 4 && wire.at("rule_edit") == "prepend" && wire.at("rules").size() == 1 &&
                wire.at("rules")[0].at("identity") == "12ffdf:17:0123456789abcdef" && !wire.at("rules")[0].contains("all") &&
                !wire.at("rules")[0].contains("match"),
                "a generation-checked prepend sends the expected generation, the edit kind and one exact-identity rule");
        Require(f.agent.lastParseValid, "the agent's own parser accepts a generation-checked prepend");
        Require(committed.status.at("generation") == 5 && committed.status.at("rules").size() == 2 &&
                committed.status.at("rules")[0].at("identity") == "12ffdf:17:0123456789abcdef" &&
                committed.status.at("rules")[1].at("match") == "out_Target0",
                "the accepted generation is reported and the owned rule is inserted ahead of the existing rules");
        Require(f.agent.ownedRuleGeneration == 5, "the agent records this client's ownership of the committed generation");

        // A second prepend while an edit is owned is refused by the agent and propagated as rule_conflict.
        auto again = f.Options();
        again.rules.push_back(owned);
        again.expectedGeneration = f.agent.generation;
        again.ruleEdit = "prepend";
        const auto conflict = ExpectFailure([&] { GlesLiveDiagnostics(f.adb, again, "apply"); }, "rule_conflict");
        Require(conflict.find("already-owned") != std::string::npos, "the agent's own refusal reason reaches the caller");
        Require(f.agent.generation == 5 && f.agent.activeRules.size() == 2,
                "a refused generation-checked update has no side effect on the rules or the generation");

        // Revert is accepted only for the generation this client owns.
        auto revert = f.Options();
        revert.expectedGeneration = 5;
        revert.ruleEdit = "revert";
        const auto reverted = GlesLiveDiagnostics(f.adb, revert, "apply");
        const auto revertWire = Json::parse(f.agent.lastControl);
        Require(revertWire.at("rule_edit") == "revert" && revertWire.at("expected_generation") == 5 &&
                revertWire.at("rules").empty(),
                "a revert sends the owned generation, the edit kind and no rules");
        Require(reverted.status.at("generation") == 6 && reverted.status.at("rules").size() == 1 &&
                reverted.status.at("rules")[0].at("match") == "out_Target0" && !f.agent.ownedRuleGeneration,
                "reverting removes only the owned rule and releases ownership");

        // A stale expected generation is refused before anything is committed.
        auto stale = f.Options();
        stale.rules.push_back(owned);
        stale.expectedGeneration = 2;
        stale.ruleEdit = "prepend";
        const auto staleConflict = ExpectFailure([&] { GlesLiveDiagnostics(f.adb, stale, "apply"); }, "rule_conflict");
        Require(staleConflict.find("has changed") != std::string::npos, "the agent reports the stale generation");
        Require(f.agent.generation == 6 && f.agent.activeRules.size() == 1 && !f.agent.ownedRuleGeneration,
                "a stale generation is refused with no side effect");

        // A revert for a generation this client does not own is refused too.
        auto foreign = f.Options();
        foreign.expectedGeneration = 6;
        foreign.ruleEdit = "revert";
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, foreign, "apply"); }, "rule_conflict");
        Require(f.agent.generation == 6 && f.agent.activeRules.size() == 1, "an unowned revert changes nothing");

        // An acknowledged generation that does not advance is treated as a conflict by the host itself.
        auto echo = f.Options();
        echo.rules.push_back(owned);
        echo.expectedGeneration = f.agent.generation;
        echo.ruleEdit = "prepend";
        f.agent.commitGeneration = false;
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, echo, "apply"); }, "rule_conflict");
        f.agent.commitGeneration = true;
    }
    {
        // The shared parser is the contract: these shapes are rejected by the agent's own code.
        const std::string head = R"({"schema":"gles-live-diagnostics/1","protocol_version":2,"request_id":"r","action":")";
        using gfx::gles_live::rules::Parse;
        const auto checked = Parse(head + R"(apply","expected_generation":7,"rule_edit":"prepend","rules":[{"enabled":true,"view":"solid","identity":"12ffdf:17:0123456789abcdef"}]})",
                                   kGlesLiveControlSchema, kGlesLiveProtocol);
        Require(checked.valid && checked.expectedGeneration == 7 && checked.ruleEdit == "prepend" &&
                checked.rules.size() == 1 && checked.rules[0].hasIdentity && checked.rules[0].identityContext == 0x12ffdf,
                "the shared parser accepts a generation-checked prepend with one exact-identity rule");
        const auto cleared = Parse(head + R"(clear","expected_generation":7,"rules":[]})", kGlesLiveControlSchema, kGlesLiveProtocol);
        Require(cleared.valid && cleared.expectedGeneration == 7 && cleared.clear,
                "the shared parser accepts an expected generation on clear");
        const auto rejects = [&](const std::string& json, const char* code) {
            const auto request = Parse(head + json, kGlesLiveControlSchema, kGlesLiveProtocol);
            Require(!request.valid && request.errorCode == code,
                    std::string("the shared parser rejects ") + json + " with " + code);
        };
        rejects(R"(list","expected_generation":7,"rules":[]})", "invalid_request");
        rejects(R"(status","expected_generation":7,"rules":[]})", "invalid_request");
        rejects(R"(apply","expected_generation":"7","rules":[]})", "invalid_request");
        rejects(R"(apply","expected_generation":-1,"rules":[]})", "invalid_request");
        rejects(R"(apply","expected_generation":1.5,"rules":[]})", "invalid_request");
        rejects(R"(apply","rule_edit":"prepend","rules":[]})", "invalid_request");
        rejects(R"(clear","rule_edit":"prepend","expected_generation":7,"rules":[]})", "invalid_request");
        rejects(R"(apply","expected_generation":7,"rule_edit":"replace","rules":[]})", "invalid_request");
        rejects(R"(apply","expected_generation":7,"rule_edit":"prepend","rules":[]})", "invalid_rules");
        rejects(R"(apply","expected_generation":7,"rule_edit":"prepend","rules":[{"enabled":true,"view":"solid","match":"x"}]})", "invalid_rules");
        rejects(R"(apply","expected_generation":7,"rule_edit":"prepend","rules":[{"enabled":true,"view":"solid","all":true,"identity":"12ffdf:17:0123456789abcdef"}]})", "invalid_rules");
        rejects(R"(apply","expected_generation":7,"rule_edit":"prepend","rules":[{"enabled":false,"view":"solid","identity":"12ffdf:17:0123456789abcdef"}]})", "invalid_rules");
        rejects(R"(apply","expected_generation":7,"rule_edit":"revert","rules":[{"enabled":true,"view":"solid","identity":"12ffdf:17:0123456789abcdef"}]})", "invalid_rules");
        const auto reverted = Parse(head + R"(apply","expected_generation":7,"rule_edit":"revert","rules":[]})",
                                    kGlesLiveControlSchema, kGlesLiveProtocol);
        Require(reverted.valid && reverted.ruleEdit == "revert" && reverted.rules.empty(),
                "a revert carries no rules of its own");
    }
    {
        // Missing capability: the host refuses before the device is contacted.
        Fixture f(root);
        f.identity.conditionalRules = false;
        f.WriteJournal();
        Require(!ReadGlesLiveSession(f.job).conditionalRules, "an older agent does not advertise generation-checked updates");
        GlesLiveRule owned;
        owned.view = "solid"; owned.identity = "12ffdf:17:0123456789abcdef";
        for (const char* action : {"apply", "clear"}) {
            auto options = f.Options();
            options.rules.push_back(owned);
            options.expectedGeneration = 3;
            ExpectFailure([&] { GlesLiveDiagnostics(f.adb, options, action); }, "missing_capability");
        }
        auto listed = f.Options();
        listed.expectedGeneration = 3;
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, listed, "list"); }, "missing_capability");
        Require(f.agent.pidRequests == 0 && f.agent.controls == 0, "an unsupported generation check never reaches the device");

        // An unconditional request is unaffected by the missing capability.
        auto unconditional = f.Options();
        unconditional.rules.push_back(owned);
        const auto applied = GlesLiveDiagnostics(f.adb, unconditional, "apply");
        Require(applied.status.at("generation") == 4 && !Json::parse(f.agent.lastControl).contains("expected_generation"),
                "an unconditional apply keeps its existing contract on an older agent");

        // A generation-owned edit without an expected generation is a usage error, not a capability gap.
        f.identity.conditionalRules = true;
        f.WriteJournal();
        auto malformed = f.Options();
        malformed.rules.push_back(owned);
        malformed.ruleEdit = "prepend";
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, malformed, "apply"); }, "usage");
        malformed.ruleEdit = "append";
        malformed.expectedGeneration = 4;
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, malformed, "apply"); }, "usage");
        auto revertOnClear = f.Options();
        revertOnClear.ruleEdit = "revert";
        revertOnClear.expectedGeneration = 4;
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, revertOnClear, "clear"); }, "usage");
        Require(f.agent.controls == 1, "a malformed generation-owned edit writes no request");
    }
}

// ---- Highlight: exact identity and optional FBO on the wire, capability gate --------------------------
void RunHighlightRequest(const std::filesystem::path& root) {
    {
        Fixture f(root);
        Require(ReadGlesLiveSession(f.job).highlight, "a current agent on a full profile advertises highlighting");

        auto options = f.Options();
        options.requestId = "hl-first";
        options.identity = "12ffdf:17:0123456789abcdef";
        const auto armed = GlesLiveDiagnostics(f.adb, options, "highlight");
        const auto wire = Json::parse(f.agent.lastControl);
        Require(wire.at("action") == "highlight" && wire.at("request_id") == "hl-first" &&
                wire.at("identity") == "12ffdf:17:0123456789abcdef" &&
                wire.at("rules").empty() && !wire.contains("draw_fbo") && !wire.contains("texture_sampler"),
                "a highlight request carries the exact identity alone, with no rules and no framebuffer");
        Require(f.agent.lastParseValid, "the agent's own parser accepts an exact-identity highlight");
        Require(armed.action == "highlight" && armed.status.at("highlight").at("request_id") == "hl-first" &&
                armed.status.at("highlight").at("state") == "pending" && armed.status.at("highlight").at("draw_fbo").is_null(),
                "the armed highlight is reported with its own request ID, state and no framebuffer");
        Require(f.agent.highlightIdentity == "12ffdf:17:0123456789abcdef" && !f.agent.highlightFbo,
                "the agent armed the pulse for exactly that identity");

        // A second highlight while one is pending is refused with its own code.
        auto second = f.Options();
        second.requestId = "hl-second";
        second.identity = "12ffdf:18:0123456789abcdef";
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, second, "highlight"); }, "highlight_busy");
        Require(f.agent.highlightIdentity == "12ffdf:17:0123456789abcdef", "a busy agent keeps the first pulse");
        Require(!f.agent.answer.empty() && Json::parse(f.agent.answer).at("error_code") == "highlight_busy" &&
                Json::parse(f.agent.answer).at("request_id") == "hl-second",
                "the busy refusal names the second request, not the armed one");

        // A persistent rule mutation invalidates the pulse.
        GlesLiveRule solid;
        solid.view = "solid"; solid.match = "out_Target0";
        auto apply = f.Options();
        apply.rules.push_back(solid);
        GlesLiveDiagnostics(f.adb, apply, "apply");
        Require(!f.agent.highlightArmed, "a successful persistent rule mutation invalidates the pulse");
    }
    {
        Fixture f(root);
        auto options = f.Options();
        options.identity = "12ffdf:17:0123456789abcdef";
        options.highlightFbo = 52;
        const auto armed = GlesLiveDiagnostics(f.adb, options, "highlight");
        const auto wire = Json::parse(f.agent.lastControl);
        Require(wire.at("draw_fbo") == 52 && wire.at("identity") == "12ffdf:17:0123456789abcdef",
                "an optional framebuffer scope travels as draw_fbo beside the identity");
        Require(armed.status.at("highlight").at("draw_fbo") == 52 && f.agent.highlightFbo == 52,
                "the scoped framebuffer is echoed in the highlight status");
    }
    {
        // Framebuffer zero is a real scope, distinct from "no scope". It needs its own session: only
        // one pulse may be pending at a time.
        Fixture f(root);
        auto zero = f.Options();
        zero.identity = "12ffdf:17:0123456789abcdef";
        zero.highlightFbo = 0;
        const auto armed = GlesLiveDiagnostics(f.adb, zero, "highlight");
        Require(Json::parse(f.agent.lastControl).at("draw_fbo") == 0 && f.agent.highlightFbo == 0 &&
                armed.status.at("highlight").at("draw_fbo") == 0,
                "the default framebuffer is scoped explicitly rather than omitted");
        // An unscoped request on a session that already has a pending pulse is refused.
        auto unscoped = f.Options();
        unscoped.identity = "12ffdf:17:0123456789abcdef";
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, unscoped, "highlight"); }, "highlight_busy");
    }
    {
        // The shared parser's contract for the highlight request.
        const std::string head = R"({"schema":"gles-live-diagnostics/1","protocol_version":2,"request_id":"r","action":"highlight",)";
        using gfx::gles_live::rules::Parse;
        const auto plain = Parse(head + R"("identity":"12ffdf:17:0123456789abcdef","rules":[]})", kGlesLiveControlSchema, kGlesLiveProtocol);
        Require(plain.valid && plain.programTarget.identityContext == 0x12ffdf && plain.programTarget.identityProgram == 17 &&
                plain.programTarget.enabled && plain.programTarget.hasIdentity && !plain.programTarget.drawFbo,
                "the shared parser resolves a highlight target without a framebuffer");
        const auto scoped = Parse(head + R"("identity":"12ffdf:17:0123456789abcdef","draw_fbo":52,"rules":[]})",
                                  kGlesLiveControlSchema, kGlesLiveProtocol);
        Require(scoped.valid && scoped.programTarget.drawFbo == 52, "the shared parser accepts an unsigned framebuffer scope");
        const auto rejects = [&](const std::string& json, const char* code) {
            const auto request = Parse(head + json + R"(,"rules":[]})", kGlesLiveControlSchema, kGlesLiveProtocol);
            Require(!request.valid && request.errorCode == code,
                    std::string("the shared parser rejects highlight ") + json + " with " + code);
        };
        rejects(R"("identity":"17:0123456789abcdef")", "invalid_request");
        rejects(R"("identity":"12ffdf:17:0000000000000000")", "invalid_request");
        rejects(R"("identity":"12ffdf:17:0123456789abcdef","draw_fbo":"52")", "invalid_request");
        rejects(R"("identity":"12ffdf:17:0123456789abcdef","draw_fbo":-1)", "invalid_request");
        rejects(R"("identity":"12ffdf:17:0123456789abcdef","draw_fbo":4294967296)", "invalid_request");
        rejects(R"("identity":"12ffdf:17:0123456789abcdef","draw_fbo":2.5)", "invalid_request");
    }
    {
        // Capability gates: the agent, the draw hooks and framebuffer scoping are checked separately.
        Fixture f(root);
        f.identity.highlight = false;
        f.WriteJournal();
        Require(!ReadGlesLiveSession(f.job).highlight, "an agent without the highlight capability does not advertise it");
        auto options = f.Options();
        options.identity = "12ffdf:17:0123456789abcdef";
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, options, "highlight"); }, "missing_capability");
        Require(f.agent.pidRequests == 0 && f.agent.controls == 0, "a missing highlight capability never reaches the device");

        // A full draw profile is required: a bind-only session advertises neither coverage nor highlight.
        f.identity.highlight = true;
        f.hookProfile = "live";
        f.WriteJournal();
        Require(!ReadGlesLiveSession(f.job).highlight, "highlighting requires the full draw profile");
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, options, "highlight"); }, "missing_capability");
        Require(f.agent.controls == 0, "a bind-only session writes no highlight request");

        // Framebuffer scoping needs its own capability.
        f.hookProfile = "full";
        f.identity.drawFbo = false;
        f.WriteJournal();
        Require(ReadGlesLiveSession(f.job).highlight && !ReadGlesLiveSession(f.job).drawFbo,
                "highlighting stays available when only framebuffer scoping is missing");
        auto unscoped = f.Options();
        unscoped.identity = "12ffdf:17:0123456789abcdef";
        const auto armed = GlesLiveDiagnostics(f.adb, unscoped, "highlight");
        Require(armed.status.contains("highlight"), "an unscoped highlight still works without the framebuffer capability");
        auto scoped = f.Options();
        scoped.identity = "12ffdf:17:0123456789abcdef";
        scoped.highlightFbo = 52;
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, scoped, "highlight"); }, "missing_capability");
        Require(f.agent.controls == 1, "only the scoped request was refused");

        // The journal advertises highlighting, but the running agent cannot intercept draws.
        Fixture g(root);
        g.agent.drawsIntercepted = false;
        auto unavailable = g.Options();
        unavailable.identity = "12ffdf:17:0123456789abcdef";
        ExpectFailure([&] { GlesLiveDiagnostics(g.adb, unavailable, "highlight"); }, "highlight_unavailable");
        Require(!g.agent.highlightArmed, "no pulse is armed when full draw interception is missing");
    }
    {
        // An incomplete identity is a usage error before anything is written.
        Fixture f(root);
        for (const char* identity : {"17:0123456789abcdef", "12ffdf:17:0000000000000000", "12ffdf:17", ""}) {
            auto options = f.Options();
            options.identity = identity;
            ExpectFailure([&] { GlesLiveDiagnostics(f.adb, options, "highlight"); }, "usage");
        }
        Require(f.agent.pidRequests == 0 && f.agent.controls == 0, "an incomplete highlight identity never reaches the device");
    }
}
void RunOverlayTransport(const std::filesystem::path& root) {
    Fixture f(root);
    auto o = f.Options();
    o.overlayLeaseId = "test-owner";
    o.overlayLeaseMs = 12000;
    o.overlayAssignments = {{"12ffdf:17:0123456789abcdef", 3}, {"12ffdf:18:1234567890abcdef", 7}};
    ExpectFailure([&] { GlesLiveDiagnostics(f.adb, o, "program-id-overlay"); }, "missing_capability");
    Require(!f.agent.controls, "older agents must not receive new actions");
    f.identity.overlay = f.identity.flash = true;
    f.identity.evidence = 1;
    f.WriteJournal();
    const auto info = ReadGlesLiveSession(f.job);
    Require(info.programIdOverlay && info.flashHighlight && info.replacementEvidence, "new journal flags were not read");
    const auto start = GlesLiveDiagnostics(f.adb, o, "program-id-overlay");
    const auto wire = Json::parse(f.agent.lastControl);
    Require(wire.at("assignments").size() == 2 && wire.at("lease_ms") == 12000 && !wire.contains("expected_lease_epoch") &&
            start.status.at("program_id_overlay").at("lease_epoch") == 17, "an initial overlay request lost its exact assignment or lease");
    o.expectedOverlayEpoch = 17;
    const auto heartbeat = GlesLiveDiagnostics(f.adb, o, "program-id-overlay");
    Require(Json::parse(f.agent.lastControl).at("expected_lease_epoch") == 17 &&
            heartbeat.status.at("generation") == start.status.at("generation"), "renewal is not bound to the existing epoch/generation");
    o.expectedOverlayEpoch = 12;
    ExpectFailure([&] { GlesLiveDiagnostics(f.adb, o, "program-id-overlay"); }, "program_id_conflict");
    o.expectedOverlayEpoch = 17;
    o.overlayAssignments.clear();
    const auto stop = GlesLiveDiagnostics(f.adb, o, "program-id-overlay");
    Require(stop.status.at("program_id_overlay").at("state") == "released", "the owning client did not send an explicit release");
    o.identity = "12ffdf:17:0123456789abcdef";
    o.highlightFbo = 5;
    const auto flash = GlesLiveDiagnostics(f.adb, o, "program-id-flash");
    const auto pulse = Json::parse(f.agent.lastControl);
    Require(flash.status.at("highlight").at("identity") == o.identity && pulse.value("draw_fbo", 0) == 5 &&
            pulse.value("lease_id", "") == "test-owner", "flash request lost scope or ownership");
}
} // namespace

void RunGlesLiveSessionTests(const std::filesystem::path& root) {
    const auto directory = root / "gles-live-session";
    std::filesystem::remove_all(directory);
    std::filesystem::create_directories(directory);
    RunSessionDiscovery(directory);
    RunCapabilityDiscovery(directory);
    RunInventoryPaging(directory);
    RunCoverageRefusals(directory);
    RunGenerationGatedApply(directory);
    RunHighlightRequest(directory);
    RunOverlayTransport(directory);
    std::filesystem::remove_all(directory);
    std::cout << "GLES live session checks passed\n";
}
} // namespace gfx::tests

#ifdef GFXRECON_GLES_LIVE_SESSION_TESTS_MAIN
// Standalone entry point: compile this file with the shared core library to run only these checks.
int main() {
    const auto root = std::filesystem::temp_directory_path() /
        ("gfx-gles-live-session-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    try {
        std::filesystem::create_directories(root);
        gfx::tests::RunGlesLiveSessionTests(root);
        std::filesystem::remove_all(root);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
#endif
