// Device-free fake ADB tests for the live shader diagnostics actions on an open GLES session.
#include "capture/gles_capture.h"
#include "core/artifacts.h"
#include "core/gles_capability.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace gfx::tests {
namespace {
constexpr const char* kPackage = "test.gles";
constexpr const char* kSerial = "phone-a";
constexpr const char* kPid = "4242";
constexpr const char* kJob = "live-job";
constexpr const char* kRemoteDir = "files/gles-live-job";

void Require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error("GLES live diagnostics check failed: " + message);
}
std::string ReadText(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    Require(bool(input), "Cannot read " + path.u8string());
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}
void WriteText(const std::filesystem::path& path, const std::string& text) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    Require(bool(output), "Cannot write " + path.u8string());
    output << text;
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
    throw std::runtime_error("Expected live diagnostics to fail with " + code);
}

// What the fake application does with each request. The default answers every request with a status.
struct FakeAgent {
    bool running = true;
    bool closed = false;            // true: the session was stopped or restored
    bool protocol = true;           // false: the session journal says the agent has no live diagnostics
    bool answer = true;             // false: the agent never answers
    bool truncateRules = false;      // emulate an older agent dropping the last rule
    bool reject = false;            // answer with ok:false and error_code
    std::string rejectCode = "invalid_rules", rejectMessage = "a rule is missing its view";
    bool screenshot = true;         // false: screencap returns nothing usable
    bool malformedScreenshot = false;
    std::string lastControl;        // the JSON the host wrote to diag-control.json
    unsigned controls = 0, statusReads = 0, screenshots = 0, pidRequests = 0;

    Json Status(const std::string& requestId, const std::string& action) const {
        Json status{{"schema", "gles-live-diagnostics-status/1"}, {"protocol_version", kGlesLiveProtocol}, {"request_id", requestId},
            {"action", action}, {"ok", !reject}, {"error_code", reject ? rejectCode : ""}, {"error", reject ? rejectMessage : ""},
            {"generation", 3}, {"hook_profile", "live"}, {"draw_counts_available", false},
            {"draw_counts_reason", "the session's hook profile does not intercept draw calls"},
            {"views", {"solid", "tint", "uv", "uv_density", "program_id"}},
            {"rules", Json::array({{{"enabled", true}, {"view", "solid"}, {"match", "out_Target0"}}})},
            {"counters", {{"programs_seen", 12}, {"binds_original", 40}, {"binds_replacement", 8}, {"draws_replacement", nullptr},
                          {"replacements_built", 4}, {"replacements_deleted", 0}, {"replacements_live", 4},
                          {"uniforms_translated", 120}, {"uniforms_seeded", 30}, {"uniforms_dropped", 1},
                          {"uniforms_unmapped", 0}, {"build_failures", 0}, {"gl_errors_drained", 2}}},
            {"programs", Json::array({{{"identity", "12ffdf:17:0123456789abcdef"}, {"program", 17}, {"binds", 20}, {"draws", nullptr},
                                       {"replaced", true}, {"view", "solid"}, {"fragment_bytes", 2634},
                                       {"fragment_digest", "0123456789abcdef"}, {"preview", "#version 310 es"}}})},
            {"failures", Json::array()}};
        return status;
    }
};

struct FakeDevice {
    FakeAgent* agent = nullptr;
    std::string currentPid = kPid;
    bool cancelOnRead = false;
    std::atomic_bool* cancel = nullptr;

    ProcessResult Run(const ProcessRequest& request, const std::atomic_bool*) const {
        const auto& type = request.arguments[2];
        const auto words = ShellWords(request.arguments[3]);
        if (type == "shell") {
            if (words[0] == "pidof") {
                ++agent->pidRequests;
                return agent->running ? ProcessResult{0, std::string(currentPid) + "\n"} : ProcessResult{0, ""};
            }
            if (words[0] == "true") return ProcessResult{0, ""};
            if (words[0] == "run-as" && words[1] == kPackage && words[2] == "sh" && words[3] == "-c") {
                const auto& script = words[4];
                if (script.rfind("printf ", 0) == 0 && script.find("diag-control.json") != std::string::npos) {
                    const auto arguments = ShellWords(script);
                    Require(arguments.size() > 2 && arguments[1] == "%s", "the control write uses a fixed printf format");
                    agent->lastControl = arguments[2];
                    ++agent->controls;
                    Require(script.find(std::string(kRemoteDir) + "/diag-control.json.tmp") != std::string::npos &&
                            script.find("mv ") != std::string::npos, "the control file is written atomically in the job directory");
                    return ProcessResult{0, ""};
                }
                if (script.find("cat ") != std::string::npos && script.find("diag-status.json") != std::string::npos) {
                    ++agent->statusReads;
                    if (cancelOnRead && cancel) cancel->store(true);
                    if (!agent->answer || agent->lastControl.empty()) return ProcessResult{0, ""};
                    const auto control = Json::parse(agent->lastControl);
                    const auto action = control.at("action").get<std::string>();
                    auto status = agent->Status(control.at("request_id").get<std::string>(), action);
                    if (action == "apply" || action == "clear") status["rules"] = control.at("rules");
                    if (agent->truncateRules && status["rules"].size() > 1) status["rules"].erase(1);
                    return ProcessResult{0, status.dump()};
                }
            }
            throw std::runtime_error("Unexpected fake-device shell command: " + request.arguments[3]);
        }
        if (type == "exec-out" && words[0] == "screencap") {
            ++agent->screenshots;
            if (!agent->screenshot) return ProcessResult{1, ""};
            WriteText(request.stdoutFile, agent->malformedScreenshot ? std::string(256, 'p') :
                      "\x89PNG\r\n\x1a\n" + std::string(236, 'p') + std::string("\0\0\0\0IEND\xae\x42\x60\x82", 12));
            return ProcessResult{0, ""};
        }
        throw std::runtime_error("Unexpected fake-device command: " + type + " " + request.arguments[3]);
    }
};

struct Fixture {
    std::filesystem::path job;
    std::filesystem::path journal;
    FakeAgent agent;
    FakeDevice device;
    std::atomic_bool cancel{false};
    AdbConnection adb;

    explicit Fixture(const std::filesystem::path& root)
        : job(root / "gles-live" / "job-live-job"), journal(job / "device-journal.json"),
          adb{"fake-adb", kSerial, &cancel, [this](const ProcessRequest& request, const std::atomic_bool* token) {
              return device.Run(request, token);
          }} {
        std::filesystem::remove_all(job);
        std::filesystem::create_directories(job);
        device.agent = &agent;
        device.cancel = &cancel;
        WriteJournal();
    }
    void WriteJournal() {
        AtomicJson(journal, {{"schema", kGlesJournalSchema}, {"serial", kSerial}, {"package", kPackage}, {"job_id", kJob},
            {"mode", "session"}, {"cleanup_state", agent.closed ? "restored" : "session_ready"}, {"restored", agent.closed}, {"pid", kPid},
            {"previous_debug_app", "null"}, {"owned_paths", Json::array()}, {"forward_port", 0}, {"captures", Json::array()},
            {"hook_profile", "live"}, {"live_diagnostics", agent.protocol},
            {"agent_identity", {{"schema", kGlesAgentSchema}, {"backend", kGlesBackend}, {"api", kGlesApi},
                {"serializer_version", kGlesSerializerVersion}, {"abi", "arm64-v8a"}, {"trace_version", kGlesTraceVersion},
                {"agent_version", "1"}, {"binary_sha256", std::string(64, 'a')},
                {"live_shader_diagnostics_protocol", agent.protocol ? kGlesLiveProtocol : 0}}}});
    }
    GlesLiveDiagnosticsOptions Options() const {
        GlesLiveDiagnosticsOptions options;
        options.session = job;
        options.timeout = std::chrono::seconds(2);
        options.ackTimeout = std::chrono::seconds(1);
        return options;
    }
};

void RunListApplyClear(Fixture& f) {
    const auto listed = GlesLiveDiagnostics(f.adb, f.Options(), "list");
    Require(listed.action == "list" && listed.status.at("request_id") == listed.requestId && listed.status.value("ok", false),
        "list is answered with a status that names the request");
    Require(listed.status.at("programs").size() == 1 && listed.status.at("programs")[0].at("draws").is_null() &&
            listed.status.at("counters").at("draws_replacement").is_null() && listed.status.value("draw_counts_available", true) == false,
        "draw counts are reported as unavailable, not zero, without draw interception");
    Require(listed.status.at("counters").at("binds_replacement") == 8 && listed.status.at("programs")[0].at("replaced") == true,
        "the status reports replacement binds and which programs are replaced");

    auto apply = f.Options();
    GlesLiveRule solid;
    solid.view = "solid"; solid.match = "out_Target0";
    apply.rules.push_back(solid);
    const auto applied = GlesLiveDiagnostics(f.adb, apply, "apply");
    Require(applied.status.at("action") == "apply" && applied.status.at("counters").at("replacements_live") == 4,
        "apply returns the resulting status");
    const auto control = Json::parse(f.agent.lastControl);
    Require(control.at("schema") == "gles-live-diagnostics/1" && control.at("protocol_version") == kGlesLiveProtocol &&
            control.at("action") == "apply" && control.at("rules").size() == 1 && control.at("rules")[0].at("view") == "solid" &&
            control.at("rules")[0].at("match") == "out_Target0" && !control.at("rules")[0].contains("source"),
        "the host sends a versioned rule set with no shader text");

    const auto cleared = GlesLiveDiagnostics(f.adb, f.Options(), "clear");
    Require(cleared.status.at("action") == "clear" && Json::parse(f.agent.lastControl).at("rules").empty(),
        "clear sends an empty rule set");
    Require(f.agent.controls == 3, "each action writes exactly one request");

    GlesLiveRule tint;
    tint.view = "tint"; tint.match = "a comment's \"quoted text\"";
    apply.rules.push_back(tint);
    const auto multi = GlesLiveDiagnostics(f.adb, apply, "apply");
    Require(multi.status.at("rules") == GlesLiveRulesJson(apply.rules), "both rules round-trip in order");
    f.agent.truncateRules = true;
    ExpectFailure([&] { GlesLiveDiagnostics(f.adb, apply, "apply"); }, "rule_ack_mismatch");
    f.agent.truncateRules = false;
}

void RunScreenshot(Fixture& f) {
    auto options = f.Options();
    options.label = "solid-view";
    const auto shot = GlesLiveDiagnostics(f.adb, options, "screenshot");
    Require(std::filesystem::is_regular_file(shot.screenshot) && std::filesystem::file_size(shot.screenshot) == 256,
        "the screenshot image is written under the session directory");
    Require(shot.record.parent_path() == shot.screenshot.parent_path() && std::filesystem::is_regular_file(shot.record),
        "the record is written beside the image");
    const auto record = Json::parse(ReadText(shot.record));
    Require(record.at("schema") == "gles-live-screenshot/1" && record.at("image") == shot.screenshot.u8string() &&
            record.at("rule_set").size() == 1 && record.at("counters").at("replacements_live") == 4 &&
            record.at("note").get<std::string>().find("not a replayed frame") != std::string::npos,
        "the record names the rule set, the counters and states that the image is a device screenshot");
    Require(shot.screenshot.filename().u8string().rfind("solid-view-", 0) == 0, "the label names the image");

    // A failed screenshot is reported for that screenshot only; the session stays open.
    f.agent.screenshot = false;
    ExpectFailure([&] { GlesLiveDiagnostics(f.adb, options, "screenshot"); }, "screenshot_failed");
    f.agent.screenshot = true;
    f.agent.malformedScreenshot = true;
    ExpectFailure([&] { GlesLiveDiagnostics(f.adb, options, "screenshot"); }, "screenshot_failed");
    f.agent.malformedScreenshot = false;
    const auto again = GlesLiveDiagnostics(f.adb, options, "screenshot");
    Require(std::filesystem::is_regular_file(again.screenshot), "the session keeps working after a failed screenshot");
}

void RunRefusals(const std::filesystem::path& root) {
    {
        Fixture f(root);
        f.agent.closed = true;
        f.WriteJournal();
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, f.Options(), "list"); }, "no_session");
        Require(f.agent.controls == 0 && f.agent.pidRequests == 0, "a closed session writes nothing and does not query the device");
    }
    {
        Fixture f(root);
        f.agent.running = false;
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, f.Options(), "list"); }, "app_not_running");
        Require(f.agent.controls == 0, "a restarted application is detected before any request is written");
        f.agent.running = true;
        f.device.currentPid = "9999";
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, f.Options(), "status"); }, "app_not_running");
        Require(f.agent.controls == 0, "a different application process is detected before any request is written");
    }
    {
        Fixture f(root);
        const AdbConnection other{"fake-adb", "phone-b", nullptr, [](const ProcessRequest&, const std::atomic_bool*) -> ProcessResult {
            throw std::runtime_error("the wrong device must not be contacted");
        }};
        ExpectFailure([&] { GlesLiveDiagnostics(other, f.Options(), "list"); }, "wrong_device");
    }
    {
        Fixture f(root);
        f.agent.protocol = false;
        f.WriteJournal();
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, f.Options(), "list"); }, "missing_capability");
        Require(f.agent.controls == 0 && f.agent.pidRequests == 0, "an unsupported agent is rejected before the device is contacted");
    }
    {
        Fixture f(root);
        f.agent.reject = true;
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, f.Options(), "apply"); }, "invalid_request");
        f.agent.rejectCode = "unsupported_protocol_version";
        f.agent.rejectMessage = "unsupported protocol_version '2'";
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, f.Options(), "list"); }, "missing_capability");
    }
    {
        Fixture f(root);
        f.agent.answer = false;
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, f.Options(), "list"); }, "agent_unresponsive");
    }
    {
        Fixture f(root);
        f.device.cancelOnRead = true;
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, f.Options(), "list"); }, "cancelled");
        Require(f.cancel.load(), "cancellation was requested");
        // The screenshot is captured before the cancellation arrives, so only its staging file may exist:
        // no published image and no record.
        bool published = false;
        if (std::filesystem::is_directory(f.job / "live"))
            for (const auto& entry : std::filesystem::directory_iterator(f.job / "live"))
                if (entry.path().extension() != ".partial") published = true;
        Require(!published, "a cancelled action publishes no result");
        Require(Json::parse(ReadText(f.journal)).value("cleanup_state", "") == "session_ready", "the session stays open after cancellation");
    }
    {
        Fixture f(root);
        auto options = f.Options();
        options.requestId = "bad id";
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, options, "list"); }, "usage");
        options = f.Options();
        GlesLiveRule rainbow;
        rainbow.view = "rainbow"; rainbow.match = "x";
        options.rules.push_back(rainbow);
        ExpectFailure([&] { GlesLiveDiagnostics(f.adb, options, "apply"); }, "usage");
        Require(f.agent.controls == 0, "a malformed request is rejected before anything is written");
    }
}
} // namespace

void RunGlesLiveDiagnosticsTests(const std::filesystem::path& root) {
    const auto directory = root / "gles-live-fixture";
    std::filesystem::remove_all(directory);
    {
        Fixture f(directory);
        RunListApplyClear(f);
        RunScreenshot(f);
    }
    RunRefusals(directory);
    std::filesystem::remove_all(directory);
    std::cout << "GLES live diagnostics checks passed\n";
}
} // namespace gfx::tests
