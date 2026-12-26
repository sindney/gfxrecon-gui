// Device-free fake ADB/JDWP tests for the finite Android GLES capture backend.
#include "capture/gles_capture.h"
#include "core/artifacts.h"
#include "core/gles_capability.h"
#include "platform/process.h"
#include "replay/replay.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#ifndef GFXRECON_GLES_VALIDATOR_STUB
#error "GFXRECON_GLES_VALIDATOR_STUB must point to the fake pinned validator executable"
#endif

namespace gfx::tests {
namespace {
constexpr const char* kPackage = "test.gles";
constexpr const char* kSerial = "phone-a";
constexpr const char* kActivity = "test.gles/MainActivity";
constexpr const char* kPid = "4242";
constexpr char kTraceText[] = "APITRACE-GLES-14.0\0frame\0draw\0swap\0end\n";
constexpr size_t kTraceSize = sizeof(kTraceText) - 1;

void Require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error("GLES fake-device check failed: " + message);
}
std::string ReadText(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    Require(bool(input), "Cannot read " + path.u8string());
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}
Json ReadJson(const std::filesystem::path& path) { return Json::parse(ReadText(path)); }
Json LoadJson(const std::filesystem::path& path) { return ReadJson(path); }
bool EndsWith(const std::string& value, const std::string& suffix) {
    return value.size() >= suffix.size() && value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}
void WriteText(const std::filesystem::path& path, const std::string& text) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    Require(bool(output), "Cannot write " + path.u8string());
    output.write(text.data(), static_cast<std::streamsize>(text.size()));
    Require(bool(output), "Cannot finish writing " + path.u8string());
}
std::vector<std::string> ShellWords(const std::string& command) {
    std::vector<std::string> words;
    std::string word;
    char quote = 0;
    bool active = false;
    for (char c : command) {
        if (quote) {
            if (c == quote) quote = 0;
            else word += c;
        } else if (c == '\'' || c == '"') {
            quote = c;
            active = true;
        } else if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            if (active) { words.push_back(word); word.clear(); active = false; }
        } else {
            word += c;
            active = true;
        }
    }
    Require(!quote, "Unbalanced fake-device shell quoting");
    if (active) words.push_back(word);
    return words;
}
bool Has(const std::vector<std::string>& words, const std::string& value) {
    return std::find(words.begin(), words.end(), value) != words.end();
}
std::string Join(const std::vector<std::string>& words) {
    std::ostringstream text;
    for (const auto& word : words) text << '[' << word << ']';
    return text.str();
}
bool ErrorHas(const std::exception& error, const std::string& code) {
    const std::string text = error.what();
    // A cancelled ADB request is surfaced by AdbConnection as a generic
    // "Operation cancelled." before the CLI maps it to its cancelled exit code.
    if (code == "cancelled" && text.find("Operation cancelled") != std::string::npos) return true;
    return text.rfind(code + ":", 0) == 0;
}
template <class F> std::string ExpectFailure(F function, const std::string& code) {
    try { function(); }
    catch (const std::exception& error) {
        Require(ErrorHas(error, code), "Expected error " + code + ", got: " + error.what());
        return error.what();
    }
    throw std::runtime_error("Expected GLES capture to fail with " + code);
}
Json CompleteRecord(const std::string& jobId, const std::string& sha, uint64_t bytes,
                    const std::string& remoteJobDirectory, const std::string& id = "correct") {
    const auto remote = "/data/data/" + std::string(kPackage) + "/" + remoteJobDirectory;
    return {{"schema", "gles-agent-status/1"}, {"complete", true}, {"record_id", id},
        {"backend", kGlesBackend}, {"api", kGlesApi}, {"serial", kSerial}, {"package", kPackage},
        {"job_id", jobId}, {"pid", 42}, {"agent_version", "1"}, {"serializer_version", kGlesSerializerVersion},
        {"frame_count", 1}, {"call_count", 7}, {"bytes", bytes}, {"sha256", sha},
        {"status_path", remote + "/complete.json"}, {"trace_path", remote + "/capture.trace"},
        {"limiting_reason", "frame_limit"}, {"error_code", ""}};
}

struct ValidatorSidecarState {
    std::filesystem::path path;
    bool armed = false, existed = false;
    std::string original;
    void Arm(const std::filesystem::path& validator) {
        path = std::filesystem::u8path(validator.u8string() + ".capabilities.json");
        existed = std::filesystem::is_regular_file(path);
        if (existed) original = ReadText(path);
        armed = true;
    }
    void Restore() noexcept {
        if (!armed) return;
        try {
            if (existed) {
                std::ofstream output(path, std::ios::binary | std::ios::trunc);
                output.write(original.data(), static_cast<std::streamsize>(original.size()));
            } else {
                std::error_code ignored;
                std::filesystem::remove(path, ignored);
            }
        } catch (...) {}
        path.clear();
        armed = false;
    }
};

struct Fixture {
    std::filesystem::path directory;
    std::filesystem::path agent, validator;
    ValidatorSidecarState& validatorSidecar;
    std::string trace, traceSha, agentSha, validatorSha;
    uint64_t traceBytes = 0;

    explicit Fixture(const std::filesystem::path& root, ValidatorSidecarState& sidecar)
        : directory(root / "gles-fake-device"), validatorSidecar(sidecar) {
        std::filesystem::create_directories(directory);
        agent = directory / "libgles-agent.so";
        validator = std::filesystem::u8path(GFXRECON_GLES_VALIDATOR_STUB);
        Require(std::filesystem::is_regular_file(validator), "GFXRECON_GLES_VALIDATOR_STUB is not a regular file");
        trace.assign(kTraceText, kTraceSize);
        traceBytes = trace.size();
        WriteText(directory / "fixed.trace", trace);
        traceSha = Sha256File(directory / "fixed.trace");
        WriteText(agent, "fake arm64 GLES agent\n");
        agentSha = Sha256File(agent);
        AtomicJson(std::filesystem::u8path(agent.u8string() + ".capabilities.json"),
            {{"schema", kGlesAgentSchema}, {"backend", kGlesBackend}, {"api", kGlesApi},
             {"serializer_version", kGlesSerializerVersion}, {"abi", "arm64-v8a"},
             {"trace_version", kGlesTraceVersion}, {"agent_version", "1"}, {"binary_sha256", agentSha}});
        validatorSha = Sha256File(validator);
        validatorSidecar.Arm(validator);
        AtomicJson(validatorSidecar.path,
            {{"schema", 1}, {"backend", kGlesBackend}, {"api", kGlesApi},
             {"version", "apitrace info 14.0 (pinned)"}, {"validator_command", "info"},
             {"trace_version", kGlesTraceVersion}, {"binary_sha256", validatorSha},
             {"license", "MIT"}, {"license_file", "licenses/apitrace.txt"}});
        Require(bool(ReadGlesAgentCapability(agent).at("binary_sha256") == agentSha), "Agent capability manifest is not checksum-verified");
        Require(InspectGlesValidator({{"apitrace", validator.u8string()}}).available, "Pinned validator stub is not available");
    }
    GlesCaptureOptions Options(const std::string& jobId) const {
        GlesCaptureOptions options;
        options.output = directory / "captures";
        options.package = kPackage;
        options.activity = kActivity;
        options.launchHook = "--es mode fixture";
        options.serial = kSerial;
        options.jobId = jobId;
        options.frames = 1;
        options.flushMs = 1;
        options.agent = agent;
        options.validator = validator;
        options.enabled = true;
        options.timeout = std::chrono::seconds(2);
        return options;
    }
    std::filesystem::path Job(const std::string& jobId) const {
        return Options(jobId).output / ("job-" + jobId);
    }
    std::filesystem::path Staging(const std::string& jobId) const {
        return Job(jobId) / (".staging-" + jobId);
    }
};

struct FakePhone {
    enum class Failure { None, PortConflict, CancelWhilePaused, NativeInit, DeviceLostWhileRecording,
                         DelayedPid, MissingPid, CancelDuringPid, PidOffline, PidError, PidTimeout, InvalidPid };
    const Fixture* fixture = nullptr;
    std::string jobId;
    Failure failure = Failure::None;
    std::atomic_bool* cancel = nullptr;
    std::string debugApp = "null";
    std::string staleRecordId;
    unsigned devices = 0, propertyRequests = 0, packageRequests = 0, processRequests = 0;
    unsigned runAsId = 0, setDebugApp = 0, clearDebugApp = 0, launches = 0, pidRequests = 0;
    unsigned forwardFailures = 0, forwards = 0, forwardRemovals = 0, forceStops = 0, injections = 0;
    unsigned statusPolls = 0, runningPolls = 0, stalePolls = 0, traceDownloads = 0, completionDownloads = 0;
    unsigned agentUploads = 0, configUploads = 0, privateCopies = 0, remoteRemovals = 0, logReads = 0;
    bool appPaused = false, appRunning = false, nativeLoaded = false, remoteDirectoryCreated = false;
    bool cancelledWhilePaused = false;
    std::set<std::string> activeForwards;
    uint16_t selectedPort = 0;

    ProcessResult Ok(const std::string& output = {}) const { return ProcessResult{0, output}; }
    ProcessResult Fail(const std::string& output) const { return ProcessResult{1, output}; }
    std::string DeviceListing() const {
        return "List of devices attached\n" + std::string(kSerial) +
               " device product:fake model:FakePhone device:usb\n";
    }
    std::string DebugProcessOutput() const { return "  mDebugApp=" + debugApp + "/\n"; }
    Json Status(const std::string& id) const {
        return CompleteRecord(jobId, fixture->traceSha, fixture->traceBytes, RemoteDirectory(), id);
    }
    std::string Remote(const std::string& name) const { return RemoteDirectory() + "/" + name; }
    std::string RemoteDirectory() const { return "files/gles-" + jobId; }
    std::string RemoteAbsolute(const std::string& name) const {
        return "/data/data/" + std::string(kPackage) + "/" + Remote(name);
    }
    // The stable config name is package-wide; every other owned path is job-private.
    void RequirePrivateScript(const std::string& script) const {
        const auto job = "/data/data/" + std::string(kPackage) + "/" + RemoteDirectory();
        Require(script.find(job) == std::string::npos,
            "Absolute private path escaped the receiver's relative run-as directory");
        Require(script.find(RemoteDirectory() + "/") != std::string::npos,
            "Receiver did not use the app-private relative job directory");
    }
    void RequireJournalBeforeMutation() const {
        const auto journal = fixture->Job(jobId) / "device-journal.json";
        Require(std::filesystem::is_regular_file(journal), "Device was mutated before the durable recovery journal");
        const auto value = LoadJson(journal);
        Require(bool(value.value("schema", 0) == kGlesJournalSchema && value.value("serial", "") == kSerial &&
                value.value("package", "") == kPackage && value.value("job_id", "") == jobId),
            "Recovery journal lost its versioned job identity");
        Require(!value.value("restored", true), "Device mutation followed a completed recovery journal");
        for (const auto& entry : value.value("owned_paths", Json::array())) {
            const auto remote = entry.get<std::string>();
            Require(remote == RemoteDirectory() ||
                    remote == "/data/data/" + std::string(kPackage) + "/" + RemoteDirectory() ||
                    remote.find("/data/data/" + std::string(kPackage) + "/files/") == 0,
                "Recovery journal owns a path outside its private job directory: " + remote);
        }
    }
    void VerifyStagedUpload(const ProcessRequest& request, const std::vector<std::string>& words, bool agent) {
        Require(words.size() == 5 && words[0] == "run-as" && words[1] == kPackage && words[2] == "sh" && words[3] == "-c",
            "exec-in staging used an unexpected receiver: " + Join(words));
        Require(bool(request.stdinFile == (agent ? fixture->agent : fixture->Staging(jobId) / "agent-config.json")),
            "exec-in used the wrong local source");
        Require(std::filesystem::is_regular_file(request.stdinFile), "exec-in source is missing");
        const auto& script = words[4];
        Require(script.find(".upload-") != std::string::npos && script.find(".ack") != std::string::npos &&
                script.find(Sha256File(request.stdinFile)) != std::string::npos &&
                script.find("head -c " + std::to_string(std::filesystem::file_size(request.stdinFile))) != std::string::npos,
            "exec-in receiver did not require a private staged transfer, byte count and SHA-256");
        RequirePrivateScript(script);
        auto start = script.find(".upload-") + 8;
        auto end = script.find_first_not_of("0123456789abcdef", start);
        Require(end != std::string::npos && end - start == 24, "exec-in staging token is not unique and bounded");
        const auto token = script.substr(start, end - start);
        const auto name = agent ? "libgles-agent.so" : "agent-config.json";
        const auto pending = RemoteDirectory() + "/" + name + ".upload-" + token;
        Require(script.find(QuoteAndroidArgument(pending)) != std::string::npos, "exec-in used an unexpected private staging path");
        stagedTokens[pending] = token;
        if (agent) ++agentUploads; else ++configUploads;
    }
    ProcessResult PublishUpload(const std::vector<std::string>& words) {
        Require(words.size() == 5 && words[0] == "run-as" && words[1] == kPackage && words[2] == "sh" && words[3] == "-c",
            "Upload publication used an unexpected receiver: " + Join(words));
        const auto& script = words[4];
        RequirePrivateScript(script);
        for (auto found = stagedTokens.begin(); found != stagedTokens.end(); ++found) {
            const auto& pending = found->first;
            const auto token = found->second;
            if (script.find(QuoteAndroidArgument(pending + ".ack")) != std::string::npos &&
                script.find(QuoteAndroidArgument(pending)) != std::string::npos &&
                (script.find(QuoteAndroidArgument(token)) != std::string::npos || script.find(token) != std::string::npos)) {
                publishedUploads.insert(pending.substr(0, pending.find(".upload-")));
                stagedTokens.erase(found);
                return Ok(token);
            }
        }
        return Fail("No verified receiver acknowledgement found");
    }
    ProcessResult StatusPoll(const std::vector<std::string>& words) {
        ++statusPolls;
        Require(nativeLoaded && !appPaused, "Completion was polled before native initialization and VM resume");
        if (failure == Failure::DeviceLostWhileRecording)
            return Fail("error: device '" + std::string(kSerial) + "' not found");
        Require(words.size() == 5 && words[0] == "run-as" && words[1] == kPackage && words[2] == "sh" && words[3] == "-c",
            "Completion polling used an unexpected command: " + Join(words));
        Require(words[4].find("cat " + QuoteAndroidArgument(RemoteAbsolute("complete.json"))) != std::string::npos,
            "Completion polling did not read the job-private status path");
        if (!staleRecordId.empty() && statusPolls == 1) {
            ++stalePolls;
            auto stale = Status("stale-other-job");
            stale["job_id"] = "foreign-job";
            stale["complete"] = false;
            return Ok(stale.dump());
        }
        // Before retrieval the published trace must not exist; after validation it is the only trace copy.
        const auto published = fixture->Job(jobId) / (jobId + ".trace");
        Require(!std::filesystem::exists(published), "Trace was published before completion validation");
        return Ok(Status("correct").dump(2));
    }
    ProcessResult Download(const ProcessRequest& request, const std::vector<std::string>& words) {
        Require(words.size() == 4 && words[0] == "run-as" && words[1] == kPackage && words[2] == "cat",
            "exec-out retrieval used an unexpected command: " + Join(words));
        Require(!request.stdoutFile.empty(), "exec-out retrieval has no stdoutFile");
        Require(EndsWith(request.stdoutFile.u8string(), ".partial"), "exec-out did not write a private staging file");
        Require(words[3] == Remote("capture.trace") || words[3] == Remote("complete.json"),
            "exec-out retrieval escaped the private job directory");
        const auto source = words.back();
        Require(EndsWith(source, "capture.trace") || EndsWith(source, "complete.json"),
            "exec-out retrieval used an unexpected source: " + source);
        if (EndsWith(source, "capture.trace")) {
            ++traceDownloads;
            WriteText(request.stdoutFile, fixture->trace);
            return Ok();
        }
        if (EndsWith(source, "complete.json")) {
            ++completionDownloads;
            WriteText(request.stdoutFile, Status("correct").dump(2));
            return Ok();
        }
        return Fail("Unexpected exec-out retrieval: " + source);
    }
    ProcessResult Run(const ProcessRequest& request, const std::atomic_bool*) {
        Require(request.arguments.size() >= 3 && request.arguments[0] == "-s" && request.arguments[1] == kSerial,
            "ADB request escaped the selected device");
        const auto& type = request.arguments[2];
        if (type == "devices") {
            Require(request.arguments.size() == 4 && request.arguments[3] == "-l", "Expected adb devices -l");
            ++devices;
            return Ok(DeviceListing());
        }
        if (type == "forward") {
            if (request.arguments.size() == 4 && request.arguments[3] == "--list") {
                std::string listing;
                for (const auto& forward : activeForwards) listing += std::string(kSerial) + " " + forward + " jdwp:" + kPid + "\n";
                return Ok(listing);
            }
            Require(request.arguments.size() == 5 || request.arguments.size() == 6, "Unexpected forward operation");
            if (request.arguments[3] == "--remove") {
                Require(request.arguments.size() == 5, "Unexpected forward removal arguments");
                ++forwardRemovals;
                activeForwards.erase(request.arguments[4]);
                return Ok();
            }
            ++forwards;
            const auto& local = request.arguments[3];
            const auto& remote = request.arguments[4];
            Require(local.rfind("tcp:", 0) == 0 && remote == "jdwp:" + std::string(kPid), "Unexpected JDWP forward");
            if (failure == Failure::PortConflict && local == "tcp:39000" && ++forwardFailures == 1)
                return Fail("cannot bind listener: Address already in use");
            if (activeForwards.count(local)) return Fail("cannot bind listener: Address already in use");
            RequireJournalBeforeMutation();
            Require(debugApp == kPackage && appPaused, "JDWP forward was attempted before the paused app was launched");
            activeForwards.insert(local);
            selectedPort = static_cast<uint16_t>(std::stoul(local.substr(4)));
            return Ok(std::to_string(selectedPort));
        }
        Require(type == "shell" || type == "exec-in" || type == "exec-out", "Unexpected ADB operation: " + type);
        Require(request.arguments.size() == 4, "Unexpected ADB shell command shape");
        const auto words = ShellWords(request.arguments[3]);
        Require(!words.empty(), "Empty fake-device command");
        if (type == "exec-in") {
            RequireJournalBeforeMutation();
            VerifyStagedUpload(request, words, agentUploads == configUploads);
            return Ok();
        }
        if (type == "exec-out") return Download(request, words);
        const auto& command = words[0];
        if (command == "getprop") {
            ++propertyRequests;
            Require(words.size() == 2, "Unexpected getprop: " + Join(words));
            if (words[1] == "ro.build.version.sdk") return Ok("34\n");
            if (words[1] == "ro.product.cpu.abi") return Ok("arm64-v8a\n");
            return Ok();
        }
        if (command == "dumpsys") {
            if (words.size() >= 2 && words[1] == "activity") {
                ++processRequests;
                Require(words.size() == 3 && words[2] == "processes", "Unexpected activity process query");
                return Ok(DebugProcessOutput());
            }
            if (words.size() >= 2 && words[1] == "package") {
                ++packageRequests;
                Require(words.size() == 3 && words[2] == kPackage, "Unexpected package preflight");
                return Ok("Packages:\n  flags=[ DEBUGGABLE HAS_CODE ]\n");
            }
        }
        if (command == "run-as") {
            Require(words.size() >= 3 && words[1] == kPackage, "run-as escaped the selected package");
            if (words[2] == "id") { ++runAsId; return Ok("uid=10000(u0_a123) gid=10000\n"); }
            if (words[2] == "mkdir") {
                RequireJournalBeforeMutation();
                Require(words.size() == 5 && words[3] == "-p" && words[4] == RemoteDirectory(), "Unexpected private directory creation");
                Require(!remoteDirectoryCreated, "Private job directory was created twice");
                remoteDirectoryCreated = true;
                return Ok();
            }
            if (words[2] == "rm") {
                ++remoteRemovals;
                if (words[3] == "-f") {
                    for (size_t i = 4; i < words.size(); ++i)
                        Require(words[i].find(RemoteDirectory() + "/") == 0, "Upload cleanup touched an unrelated path");
                } else {
                    Require(words[3] == "-rf" && words.size() == 5 &&
                            (words[4] == RemoteDirectory() ||
                             words[4] == "/data/data/" + std::string(kPackage) + "/" + RemoteDirectory() ||
                             words[4] == "/data/data/" + std::string(kPackage) + "/files/gles-agent-config.json"),
                        "Recovery cleanup touched an unowned remote path");
                }
                return Ok();
            }
            if (words[2] == "cat") {
                ++logReads;
                Require(words.size() == 4 && words[3] == Remote("agent.log"), "Unexpected agent log read");
                return Ok("fake agent initialized; frame bound reached\n");
            }
            if (words[2] == "sh" && words.size() == 5 && words[3] == "-c") {
                const auto& script = words[4];
                if (script.find(".upload-") != std::string::npos && script.find(".ack") != std::string::npos)
                    return PublishUpload(words);
                if (script.find(RemoteAbsolute("complete.json")) != std::string::npos) return StatusPoll(words);
                RequireJournalBeforeMutation();
                const auto config = QuoteAndroidArgument(Remote("agent-config.json"));
                const auto stable = QuoteAndroidArgument("files/gles-agent-config.json");
                Require(script.find("cp " + config + " " + stable) != std::string::npos,
                    "Agent configuration was not copied to its stable private path");
                Require(script.find(RemoteDirectory()) != std::string::npos,
                    "Stable config copy lost its job-private source");
                ++privateCopies;
                return Ok();
            }
        }
        if (command == "am") {
            Require(words.size() >= 2, "Unexpected am command");
            if (words[1] == "set-debug-app") {
                ++setDebugApp;
                RequireJournalBeforeMutation();
                const bool wait = Has(words, "-w");
                Require(words.back() == kPackage, "Debug-app owner was not the selected package");
                Require(!wait || (words.size() == 4 && words[2] == "-w"), "Unexpected wait-for-debugger arguments");
                debugApp = kPackage;
                appPaused = wait;
                return Ok();
            }
            if (words[1] == "clear-debug-app") {
                ++clearDebugApp;
                debugApp = "null";
                return Ok();
            }
            if (words[1] == "start") {
                RequireJournalBeforeMutation();
                Require(words.size() >= 4 && words[2] == "-n" && words[3] == kActivity,
                    "Unexpected launch command: " + Join(words));
                Require(Has(words, "--es") && Has(words, "mode") && Has(words, "fixture"), "Launch hook was lost");
                Require(appPaused, "App was launched without wait-for-debugger");
                ++launches;
                appRunning = true;
                if (failure == Failure::CancelWhilePaused && cancel) {
                    cancelledWhilePaused = appPaused;
                    cancel->store(true);
                }
                return Ok("Status: ok\nLaunchState: COLD\n");
            }
            if (words[1] == "force-stop") {
                ++forceStops;
                Require(words.size() == 3 && words[2] == kPackage, "Unexpected force-stop");
                appRunning = false;
                appPaused = false;
                return Ok();
            }
        }
        if (command == "pidof") {
            if (words.size() == 3 && words[1] == "-s") {
                ++pidRequests;
                Require(words[2] == kPackage && appRunning && appPaused, "PID was queried before the paused app launched");
                if (failure == Failure::DelayedPid && pidRequests <= 2)
                    return pidRequests == 1 ? Fail("") : Ok("\r\n");
                if (failure == Failure::MissingPid) {
                    Require(pidRequests <= 31 && request.timeout.count() > 0 && request.timeout <= std::chrono::seconds(3),
                            "Launch PID queries exceeded their shared deadline");
                    return Fail("");
                }
                if (failure == Failure::CancelDuringPid) { cancel->store(true); return Fail(""); }
                if (failure == Failure::PidOffline) return Fail("error: device offline\n");
                if (failure == Failure::PidError) return ProcessResult{2, ""};
                if (failure == Failure::PidTimeout) return ProcessResult{1, "", false, true};
                if (failure == Failure::InvalidPid) return Ok("4242 4243\n");
                return Ok(std::string(kPid) + "\n");
            }
            ++runningPolls;
            Require(words.size() == 2 && words[1] == kPackage, "Unexpected liveness check");
            return appRunning ? Ok(std::string(kPid) + "\n") : Ok();
        }
        if (command == "true" && words.size() == 1) return Ok();
        throw std::runtime_error("Unexpected fake-device command: " + Join(words));
    }
    std::map<std::string, std::string> stagedTokens;
    std::set<std::string> publishedUploads;
};

struct Scenario {
    FakePhone phone;
    AdbConnection adb;
    GlesCaptureOptions options;
    std::filesystem::path priorArtifact, journal;

    Scenario(const Fixture& fixture, const std::string& jobId, FakePhone::Failure failure, std::atomic_bool* cancellation,
             const std::string& staleRecord = {}, bool createPriorArtifact = false)
        : adb{"fake-adb", kSerial, cancellation, [this](const ProcessRequest& request, const std::atomic_bool* token) {
              return phone.Run(request, token);
          }} {
        phone.fixture = &fixture;
        phone.jobId = jobId;
        phone.failure = failure;
        phone.cancel = cancellation;
        phone.staleRecordId = staleRecord;
        options = fixture.Options(jobId);
        std::filesystem::create_directories(fixture.Job(jobId));
        options.progress = [](const std::string&) {};
        options.injector = [this](const std::string& host, uint16_t port, const Json& request) {
            ++phone.injections;
            Require(host == "127.0.0.1" && port == phone.selectedPort, "JDWP injector received the wrong endpoint");
            Require(bool(request.at("library_path") == phone.RemoteAbsolute("libgles-agent.so")), "JDWP injector received the wrong private library");
            Require(request.value("progress", false) == true, "JDWP injector lost progress reporting");
            Require(request.value("breakpoint_timeout_ms", 0) == 15000, "JDWP breakpoint timeout was lost");
            Require(phone.appPaused && phone.activeForwards.count("tcp:" + std::to_string(port)) == 1,
                "JDWP injection was attempted without a paused app and owned port");
            Require(phone.nativeLoaded == false && phone.injections == 1, "JDWP injection ran twice");
            if (phone.failure == FakePhone::Failure::NativeInit) {
                phone.appPaused = false;
                return Json{{"loaded", false}, {"resumed", false}, {"breakpoint", "Application.onCreate"},
                            {"thread", 1}, {"diagnostics", "JNI_OnLoad: missing GLES tracer prerequisite"}};
            }
            phone.nativeLoaded = true;
            phone.appPaused = false;
            return Json{{"loaded", true}, {"resumed", true}, {"breakpoint", "Application.onCreate"},
                        {"thread", 1}, {"diagnostics", "fake native initialization complete"}};
        };
        journal = fixture.Job(jobId) / "device-journal.json";
        if (createPriorArtifact) {
            priorArtifact = fixture.Job(jobId) / (jobId + ".trace");
            WriteText(priorArtifact, "previously validated and published trace\n");
        }
    }
    void CheckNoPublishedTrace(const Fixture& fixture) const {
        const auto published = fixture.Job(phone.jobId) / (phone.jobId + ".trace");
        if (priorArtifact.empty()) Require(!std::filesystem::exists(published), "Failure published a partial trace");
        else Require(std::filesystem::is_regular_file(priorArtifact) &&
                    bool(ReadText(priorArtifact) == "previously validated and published trace\n"),
            "A previous completed artifact was overwritten by a failed job");
        Require(!std::filesystem::exists(fixture.Job(phone.jobId) / "manifest.json"),
            "Failure published a manifest for a partial trace");
        Require(!std::filesystem::exists(fixture.Job(phone.jobId) / "complete.json"),
            "Failure published completion evidence for a partial trace");
    }
    void CheckRecovery(const Fixture& fixture) const {
        Require(std::filesystem::is_regular_file(journal), "Recovery journal is missing");
        const auto value = LoadJson(journal);
        Require(value.value("restored", false), "Recovery journal was not marked restored");
        Require(value.value("forward_port", -1) == 0 && value.value("owned_paths", Json::array({})).empty(),
            "Recovery journal still owns device state");
        Require(value.value("debug_app_restored", false), "Recovery did not restore debug-app state");
        Require(phone.debugApp == "null", "Wait-for-debugger state was left on the device");
        Require(phone.activeForwards.empty(), "A JDWP port forward was left on the device");
        Require(!phone.appPaused && !phone.appRunning, "A paused or running app was left behind");
        Require(phone.forceStops >= 1, "Owned app was not stopped during cleanup");
        Require(phone.remoteRemovals >= 1, "Owned private remote paths were not cleaned up");
        Require(phone.clearDebugApp >= 1 && phone.processRequests >= 2,
            "Recovery did not inspect and clear the debug app");
        Require(phone.propertyRequests == 2 && phone.packageRequests == 1 && phone.runAsId == 1,
            "Preflight did not check SDK, ABI, package debuggability and private write access");
        Require(phone.agentUploads == 1 && phone.configUploads == 1 && phone.privateCopies == 1,
            "Private agent and configuration staging was incomplete");
        const auto log = ReadText(fixture.Job(phone.jobId) / "diagnostics.log");
        Require(log.find("recovery:") != std::string::npos, "Diagnostics did not retain recovery evidence");
    }
};

void RunSuccessfulCapture(const Fixture& fixture) {
    const std::string jobId = "success";
    std::atomic_bool cancel{false};
    Scenario scenario(fixture, jobId, FakePhone::Failure::None, &cancel);
    auto& phone = scenario.phone;
    const auto result = CaptureAndroidGles(scenario.adb, scenario.options);
    Require(result.jobId == jobId && result.completeRecord && result.restored, "Successful capture result is incomplete");
    Require(result.bytes == fixture.traceBytes && result.calls == 7 && result.frames == 1, "Successful capture lost bounded evidence");
    Require(result.sha256 == fixture.traceSha, "Successful capture returned the wrong trace SHA-256");
    Require(result.trace == fixture.Job(jobId) / (jobId + ".trace"), "Successful capture returned the wrong trace path");
    Require(std::filesystem::is_regular_file(result.trace) && bool(ReadText(result.trace) == fixture.trace),
        "Published trace bytes differ from the fixed fake-device trace");
    Require(Sha256File(result.trace) == fixture.traceSha, "Published trace does not match its computed SHA-256");
    Require(std::filesystem::is_regular_file(result.complete) && std::filesystem::is_regular_file(result.manifest) &&
            std::filesystem::is_regular_file(result.diagnostics) && std::filesystem::is_regular_file(result.journal),
        "Successful capture did not atomically publish all artifacts");
    const auto complete = LoadJson(result.complete);
    Require(complete.at("complete") == true && complete.at("job_id") == jobId && complete.at("sha256") == fixture.traceSha &&
            complete.at("bytes") == fixture.traceBytes && complete.value("call_count", 0) == 7 &&
            complete.value("frame_count", 0) == 1, "Completion record lost its checksum-verified bounded evidence");
    const auto manifest = LoadJson(result.manifest);
    Require(manifest.value("schema", 0) == kGlesManifestSchema && manifest.value("backend", "") == kGlesBackend &&
            manifest.value("api", "") == kGlesApi && manifest.value("job_id", "") == jobId &&
            manifest.value("serial", "") == kSerial && manifest.value("package", "") == kPackage &&
            manifest.value("abi", "") == "arm64-v8a" && manifest.value("device_state_restored", false),
        "Manifest lost its backend/API/device/app/recovery identity");
    Require(manifest.at("trace").at("sha256") == fixture.traceSha && manifest.at("trace").at("bytes") == fixture.traceBytes &&
            manifest.at("trace").at("validator").value("ContainerVersion", 0) == 6 &&
            manifest.at("trace").at("validator").value("FramesCount", 0) == 2 &&
            manifest.at("trace").at("validator").value("ActualDataSize", 0) == 1024,
        "Manifest lost pinned validator stub results or trace evidence");
    Require(manifest.at("bounds").value("requested_frames", 0) == 1 &&
            manifest.at("bounds").value("achieved_frames", 0) == 1, "Manifest lost the bounded frame contract");
    Require(manifest.at("capabilities").value("validator_version", "") == kGlesValidatorVersion &&
            manifest.at("capabilities").at("conditional_operations").contains("draw_diagnostics"),
        "Manifest lost capability gating");
    Require(result.manifestJson.at("device_state_restored") == true, "Returned manifest lost recovery status");
    Require(!std::filesystem::exists(fixture.Staging(jobId) / "capture.trace"),
        "Atomic publication did not consume the private staged trace");
    Require(ReadJson(fixture.Staging(jobId) / "complete.json") == complete,
        "Staged completion evidence differs from the published evidence");
    const auto listed = ParseAdbDevices(phone.DeviceListing());
    Require(listed.size() == 1 && listed[0].serial == kSerial && listed[0].state == "device",
        "adb devices -l output did not identify the authorized fake device");
    Require(SelectReplayTarget(ReplayMode::Android, true, kSerial, listed).serial == kSerial,
        "Fake device cannot be selected through the normal Android target contract");
    Require(phone.devices == 0 && phone.propertyRequests == 2 && phone.packageRequests == 1 &&
            phone.processRequests >= 2 && phone.runAsId == 1 && phone.setDebugApp == 1 &&
            phone.launches == 1 && phone.pidRequests == 1 && phone.forwards == 1 &&
            phone.forwardRemovals >= 1 && phone.forceStops >= 1 && phone.forceStops <= 2 && phone.injections == 1,
        "Successful capture did not use the expected bounded ADB/JDWP sequence");
    Require(phone.selectedPort == 39000 && phone.activeForwards.empty(), "Successful capture left the wrong port state");
    Require(phone.statusPolls == 1 && phone.stalePolls == 0 && phone.traceDownloads == 1 &&
            phone.completionDownloads == 1 && phone.logReads == 1,
        "Successful capture did not retrieve completion, trace and diagnostics exactly once");
    Require(phone.publishedUploads.count(phone.Remote("libgles-agent.so")) == 1 &&
            phone.publishedUploads.count(phone.Remote("agent-config.json")) == 1,
        "Private uploads were not published through checksum/ack staging");
    Require(phone.debugApp == "null" && !phone.appPaused && !phone.appRunning, "Successful capture did not restore device state");
    scenario.CheckRecovery(fixture);
    const auto log = ReadText(result.diagnostics);
    const auto validatorInfo = ParseGlesValidatorInfo(log);
    Require(log.find("fake native initialization complete") != std::string::npos &&
            log.find("fake agent initialized") != std::string::npos &&
            log.find("validator:") != std::string::npos &&
            validatorInfo.info == manifest.at("trace").at("validator"),
        "Diagnostics did not retain injector, agent and pinned validator stub evidence");
}

void RunPortConflict(const Fixture& fixture) {
    const std::string jobId = "port-conflict";
    std::atomic_bool cancel{false};
    Scenario scenario(fixture, jobId, FakePhone::Failure::PortConflict, &cancel);
    auto& phone = scenario.phone;
    const auto result = CaptureAndroidGles(scenario.adb, scenario.options);
    Require(result.restored && result.completeRecord && result.sha256 == fixture.traceSha,
        "Port-conflict recovery did not produce a complete validated result");
    Require(phone.forwardFailures == 1 && phone.forwards == 2 && phone.selectedPort == 39001,
        "Port conflict did not fall back from tcp:39000 to tcp:39001");
    Require(phone.activeForwards.empty() && phone.forwardRemovals >= 1, "Fallback port forward was not removed");
    Require(bool(ReadText(result.trace) == fixture.trace), "Fallback port capture published different trace bytes");
    scenario.CheckRecovery(fixture);
    Require(std::filesystem::is_regular_file(result.trace), "Fallback port capture did not publish its validated trace");
}

void RunCancellation(const Fixture& fixture) {
    const std::string jobId = "cancel-paused";
    std::atomic_bool cancel{false};
    Scenario scenario(fixture, jobId, FakePhone::Failure::CancelWhilePaused, &cancel, {}, true);
    auto& phone = scenario.phone;
    ExpectFailure([&] { CaptureAndroidGles(scenario.adb, scenario.options); }, "cancelled");
    Require(cancel.load(), "Fake paused launch did not request cancellation");
    Require(phone.launches == 1 && phone.cancelledWhilePaused, "Cancellation was not injected while the app was paused/waiting");
    Require(phone.pidRequests == 0 && phone.forwards == 0 && phone.injections == 0 && phone.statusPolls == 0,
        "Cancelled paused capture continued into JDWP or completion polling");
    Require(phone.forceStops >= 1 && phone.clearDebugApp >= 1 && !phone.appPaused,
        "Cancelled paused capture did not release the waiting app");
    scenario.CheckNoPublishedTrace(fixture);
    scenario.CheckRecovery(fixture);
}

void RunLaunchPidChecks(const Fixture& fixture) {
    using Failure = FakePhone::Failure;
    std::atomic_bool cancel{false};
    Scenario delayed(fixture, "delayed-pid", Failure::DelayedPid, &cancel);
    const auto session = StartAndroidGles(delayed.adb, delayed.options);
    Require(session.pid == kPid && delayed.phone.pidRequests == 3 && delayed.phone.launches == 1 &&
            delayed.phone.forwards == 1 && delayed.phone.injections == 1,
            "Late PID must only retry the query, not the launch or attachment");
    Require(StopAndroidGles(delayed.adb, session.journal).value("restored", false), "Delayed launch did not restore");

    auto checkFailure = [&](const std::string& job, Failure failure, const std::string& code, const std::string& detail) {
        std::atomic_bool cancelled{false};
        Scenario scenario(fixture, job, failure, &cancelled);
        const auto message = ExpectFailure([&] { StartAndroidGles(scenario.adb, scenario.options); }, code);
        Require(message.find(detail) != std::string::npos, "Missing PID query diagnostic: " + message);
        const auto& phone = scenario.phone;
        Require(failure == Failure::MissingPid ? phone.pidRequests > 1 : phone.pidRequests == 1,
                "Only an empty PID query should be repeated");
        Require(phone.launches == 1 && phone.forwards == 0 && phone.injections == 0,
                "Failed PID lookup repeated the launch or allocated a port");
        scenario.CheckNoPublishedTrace(fixture);
        scenario.CheckRecovery(fixture);
    };
    checkFailure("cancel-pid", Failure::CancelDuringPid, "cancelled", "cancelled");
    checkFailure("offline-pid", Failure::PidOffline, "device_disconnected", "device offline");
    checkFailure("error-pid", Failure::PidError, "jdwp_unavailable", "exit 2");
    checkFailure("timeout-pid", Failure::PidTimeout, "timeout", "pidof");
    checkFailure("invalid-pid", Failure::InvalidPid, "jdwp_unavailable", "pidof");
    checkFailure("missing-pid", Failure::MissingPid, "jdwp_unavailable", "pidof");
}

void RunStaleCompletion(const Fixture& fixture) {
    const std::string jobId = "stale-completion";
    std::atomic_bool cancel{false};
    Scenario scenario(fixture, jobId, FakePhone::Failure::None, &cancel, "stale-other-job");
    auto& phone = scenario.phone;
    const auto result = CaptureAndroidGles(scenario.adb, scenario.options);
    Require(phone.stalePolls == 1 && phone.statusPolls == 2, "Stale completion record was not rejected before the correct one");
    Require(result.completeRecord && result.jobId == jobId && result.sha256 == fixture.traceSha,
        "Correct completion record was not accepted after a stale record");
    Require(bool(LoadJson(result.complete).at("job_id") == jobId && LoadJson(result.complete).at("record_id") == "correct"),
        "Stale completion record was published instead of the correct evidence");
    Require(bool(ReadText(result.trace) == fixture.trace), "Stale-completion recovery published wrong trace bytes");
    scenario.CheckRecovery(fixture);
    const auto log = ReadText(result.diagnostics);
    Require(log.find("stale/partial completion record") == std::string::npos,
        "A well-formed foreign completion record was misclassified as malformed");
}

void RunNativeInitializationFailure(const Fixture& fixture) {
    const std::string jobId = "native-init-failure";
    std::atomic_bool cancel{false};
    Scenario scenario(fixture, jobId, FakePhone::Failure::NativeInit, &cancel, {}, true);
    auto& phone = scenario.phone;
    ExpectFailure([&] { CaptureAndroidGles(scenario.adb, scenario.options); }, "native_initialization_failed");
    Require(phone.injections == 1 && phone.selectedPort == 39000 && phone.activeForwards.empty(),
        "Native initialization failure did not close its owned forward");
    Require(phone.forwardRemovals >= 1 && phone.forceStops >= 1 && phone.clearDebugApp >= 1,
        "Native initialization failure did not clean up paused app, forward and debug state");
    Require(phone.statusPolls == 0 && phone.traceDownloads == 0 && phone.completionDownloads == 0,
        "Native initialization failure proceeded to recording or retrieval");
    scenario.CheckNoPublishedTrace(fixture);
    scenario.CheckRecovery(fixture);
    const auto log = ReadText(fixture.Job(jobId) / "diagnostics.log");
    Require(log.find("JNI_OnLoad: missing GLES tracer prerequisite") != std::string::npos,
        "Native initialization diagnostic was not retained");
}

void RunDeviceLossWhileRecording(const Fixture& fixture) {
    const std::string jobId = "device-lost";
    std::atomic_bool cancel{false};
    Scenario scenario(fixture, jobId, FakePhone::Failure::DeviceLostWhileRecording, &cancel, {}, true);
    scenario.options.deviceLossGrace = std::chrono::milliseconds(300);
    scenario.options.timeout = std::chrono::seconds(30); // must fail long before this
    auto& phone = scenario.phone;
    const auto started = std::chrono::steady_clock::now();
    ExpectFailure([&] { CaptureAndroidGles(scenario.adb, scenario.options); }, "device_disconnected");
    Require(std::chrono::steady_clock::now() - started < std::chrono::seconds(10),
        "Device loss waited out the recording timeout instead of failing fast");
    Require(phone.injections == 1 && phone.statusPolls >= 1, "Device loss was not exercised while recording");
    Require(phone.traceDownloads == 0 && phone.completionDownloads == 0, "Device loss attempted trace retrieval");
    scenario.CheckNoPublishedTrace(fixture);
}

// Recovery while the device is unreachable must not claim success or forget what it owns.
void RunRecoveryWhileDeviceUnreachable(const Fixture& fixture) {
    const auto directory = fixture.directory / "unreachable-recovery";
    std::filesystem::create_directories(directory);
    const auto journalPath = directory / "device-journal.json";
    const auto remote = "/data/data/" + std::string(kPackage) + "/files/gles-lost-job";
    AtomicJson(journalPath, {{"schema", kGlesJournalSchema}, {"serial", kSerial}, {"package", kPackage},
        {"job_id", "lost-job"}, {"previous_debug_app", "null"}, {"owned_paths", Json::array({remote})},
        {"forward_port", 39000}, {"restored", false}, {"cleanup_state", "recording"}});
    unsigned requests = 0;
    AdbConnection offline{"fake-adb", kSerial, nullptr, [&](const ProcessRequest&, const std::atomic_bool*) {
        ++requests;
        return ProcessResult{1, "error: device '" + std::string(kSerial) + "' not found"};
    }};
    ExpectFailure([&] { RestoreGlesJournal(offline, journalPath); }, "device_disconnected");
    const auto kept = ReadJson(journalPath);
    Require(!kept.value("restored", true) && kept.value("forward_port", 0) == 39000 &&
            kept.at("owned_paths").size() == 1 && kept.at("owned_paths")[0] == remote,
        "Unreachable recovery forgot the owned paths or claimed to be restored");
    Require(requests >= 1, "Unreachable recovery did not even query the device");

    // Once the device returns, the same journal restores cleanly and reports every owned item removed.
    FakePhone phone;
    phone.fixture = &fixture;
    phone.jobId = "lost-job";
    phone.debugApp = "null";
    phone.activeForwards.insert("tcp:39000");
    AdbConnection online{"fake-adb", kSerial, nullptr, [&](const ProcessRequest& request, const std::atomic_bool* token) {
        return phone.Run(request, token);
    }};
    const auto restored = RestoreGlesJournal(online, journalPath);
    const auto done = ReadJson(journalPath);
    Require(restored.value("restored", false) && done.value("restored", false) && done.at("owned_paths").empty() &&
            done.value("forward_port", -1) == 0 && phone.activeForwards.empty(),
        "Recovery after the device returned did not release every owned item");
}
} // namespace

void RunGlesFakeDeviceTests(const std::filesystem::path& root) {
    ValidatorSidecarState sidecar;
    try {
        Fixture fixture(root, sidecar);
        RunSuccessfulCapture(fixture);
        RunPortConflict(fixture);
        RunCancellation(fixture);
        RunLaunchPidChecks(fixture);
        RunStaleCompletion(fixture);
        RunNativeInitializationFailure(fixture);
        RunDeviceLossWhileRecording(fixture);
        RunRecoveryWhileDeviceUnreachable(fixture);
        std::filesystem::remove_all(fixture.directory);
        sidecar.Restore();
        std::cout << "GLES fake-device capture checks passed\n";
    } catch (...) {
        sidecar.Restore();
        throw;
    }
}
} // namespace gfx::tests
