// `doctor desktop`, `describe` and `capture desktop --api d3d12`: capability and
// controller contracts exercised with a fake process and a fake capture-library log.
// No device, no capture library and no real executable.
#include "cli/cli.h"
#include "core/tools.h"
#include "tests/d3d12_fake_capture.h"

#include <thread>

namespace gfx::tests {
namespace {
namespace fs = std::filesystem;
using namespace gfx::tests::d3d12fake;
using namespace std::chrono_literals;

void Group(const char* name, const std::function<void()>& body) {
    std::cout << "  desktop: " << name << std::endl;
    body();
}

struct Outcome { int exit = 0; Json document; };
Outcome Invoke(const std::vector<std::string>& args) {
    std::ostringstream out;
    std::atomic_bool cancel{false};
    const auto exit = cli::Main(args, out, cancel);
    return {exit, Json::parse(out.str())}; // exactly one JSON document or parse throws
}
struct Stream { int exit = 0; std::vector<Json> events; };
// A streaming command writes one JSON document per line.
Stream Run(const std::vector<std::string>& args) {
    std::ostringstream out;
    std::atomic_bool cancel{false};
    Stream result;
    result.exit = cli::Main(args, out, cancel);
    std::istringstream lines(out.str());
    for (std::string line; std::getline(lines, line);) if (!line.empty()) result.events.push_back(Json::parse(line));
    return result;
}
size_t Count(const Stream& result, const char* event) {
    size_t count = 0;
    for (const auto& item : result.events) if (item.value("event", std::string{}) == event) ++count;
    return count;
}
// A failing expectation names the case, the exit code and every emitted event.
void ExpectExit(const Stream& result, int expected, const char* label) {
    if (result.exit == expected) return;
    std::ostringstream detail;
    detail << label << ": expected exit " << expected << ", got " << result.exit << "; events:";
    for (const auto& event : result.events) detail << "\n  " << event.dump();
    throw std::runtime_error(detail.str());
}
const Json* Find(const Stream& result, const char* event, size_t occurrence = 0) {
    for (const auto& item : result.events) if (item.value("event", std::string{}) == event && occurrence-- == 0) return &item;
    return nullptr;
}

// Bounds a controller run that never reaches its end, so a broken expectation
// fails the test instead of hanging it.
class Watchdog {
public:
    Watchdog(std::atomic_bool& cancel, std::chrono::milliseconds limit) : cancel_(cancel) {
        worker_ = std::thread([this, limit] {
            const auto until = std::chrono::steady_clock::now() + limit;
            while (!stop_ && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(20ms);
            if (!stop_) { fired_ = true; cancel_ = true; }
        });
    }
    ~Watchdog() { Stop(); }
    void Stop() { stop_ = true; if (worker_.joinable()) worker_.join(); }
    bool Fired() const { return fired_; }
private:
    std::atomic_bool& cancel_;
    std::atomic_bool stop_{false}, fired_{false};
    std::thread worker_;
};

// Tool resolution reads local-tools.json from the working directory first, so the
// whole run stands in a directory that has none.
struct WorkingDirectory {
    fs::path previous;
    explicit WorkingDirectory(const fs::path& next) : previous(fs::current_path()) { fs::current_path(next); }
    ~WorkingDirectory() { std::error_code ignored; fs::current_path(previous, ignored); }
};

// A D3D12 tool set the capability probe accepts: a replay binary that lists D3D12
// (this test executable), the Agility SDK runtime beside it and three x64 libraries.
struct ToolSet {
    fs::path root, tools, capture, app;
    ToolSet(const fs::path& base, const std::string& self) : root(base), tools(base / "tools"), capture(base / "capture"), app(base / "app") {
        fs::remove_all(root);
        fs::create_directories(tools / "D3D12");
        fs::create_directories(capture);
        fs::create_directories(app);
#ifdef _WIN32
        fs::copy_file(fs::u8path(self), tools / "gfxrecon-replay.exe");
#endif
        Write(tools / "D3D12" / "D3D12Core.dll", "agility runtime");
        for (const auto* library : kLibraries) WritePe(capture / library, 0x8664);
        Write(app / "game.exe", "game");
        Write(app / "data.bin", "data");
    }
    gfx::ToolMap Map() const { return {{"d3d12_tools", tools.u8string()}, {"d3d12_capture", capture.u8string()}}; }
    std::vector<std::string> ApplicationNames() const { return Names(app); }
    fs::path Game() const { return app / "game.exe"; }
};

void DoctorAndDescribe(const fs::path& base, const std::string& self) {
    const auto root = base / "doctor";
    fs::remove_all(root);
    const auto settings = root / "settings";
    fs::create_directories(settings);
    const ToolSet toolSet(root / "toolset", self);
    Write(settings / "gfxrecon_tools.json", Json(toolSet.Map()).dump(2));

    const auto doctor = Invoke({"doctor", "desktop", "--quiet", "--settings-dir", settings.u8string()});
    CHECK(doctor.exit == cli::kOk && doctor.document["ok"] == true);
    const auto& result = doctor.document["result"];
    const auto& apis = result["apis"];
    CHECK(apis.contains("opengl") && apis.contains("vulkan") && apis.contains("d3d12"));
    // The other desktop APIs are unchanged by the D3D12 entry.
    CHECK(apis["opengl"]["backend"] == "apitrace" && apis["vulkan"]["backend"] == "gfxreconstruct");
    const auto& d3d12 = apis["d3d12"];
    CHECK(d3d12["backend"] == "gfxreconstruct");
#if defined(_WIN32) && defined(_WIN64)
    CHECK(d3d12["supported"] == true && d3d12["available"] == true && d3d12["code"] == "available");
    CHECK(!d3d12.contains("reason"));
    CHECK(d3d12["tools"] == toolSet.tools.u8string() && d3d12["capture"] == toolSet.capture.u8string());
    CHECK(d3d12["replay"] == (toolSet.tools / "gfxrecon-replay.exe").u8string());
    CHECK(d3d12["agility_runtime"] == (toolSet.tools / "D3D12" / "D3D12Core.dll").u8string());
    CHECK(d3d12["frame_replay"] == true && d3d12["draw_replay"] == true);
#else
    CHECK(d3d12["supported"] == false && d3d12["available"] == false && d3d12["code"] == "unsupported_platform");
    CHECK(d3d12.contains("reason") && d3d12["reason"].is_string() && !d3d12["reason"].get<std::string>().empty());
#endif
    CHECK(result["d3d12_pending_restorations"].is_array() && result["d3d12_pending_restorations"].empty());

    // An unconfigured tool set is missing_tool with a reason on Windows.
    const auto unconfigured = root / "unconfigured";
    fs::create_directories(unconfigured);
    const auto bare = Invoke({"doctor", "desktop", "--quiet", "--settings-dir", unconfigured.u8string()});
    CHECK(bare.exit == cli::kOk);
    const auto& bareD3d12 = bare.document["result"]["apis"]["d3d12"];
    CHECK(bareD3d12["available"] == false && bareD3d12.contains("reason") && !bareD3d12["reason"].get<std::string>().empty());
#if defined(_WIN32) && defined(_WIN64)
    CHECK(bareD3d12["supported"] == true && bareD3d12["code"] == "missing_tool");
#endif

    // describe carries the same entry.
    const auto described = Invoke({"describe", "--quiet", "--settings-dir", settings.u8string()});
    CHECK(described.exit == cli::kOk);
    const auto& describedApis = described.document["result"]["desktop_capture"]["apis"];
    CHECK(describedApis.contains("d3d12") && describedApis["d3d12"]["backend"] == "gfxreconstruct");
    CHECK(describedApis["d3d12"]["supported"] == d3d12["supported"] && describedApis["d3d12"]["code"] == d3d12["code"]);
}

void PendingRestorationReport(const fs::path& base, const std::string& self) {
    const auto root = base / "pending";
    fs::remove_all(root);
    const auto settings = root / "settings";
    fs::create_directories(settings);
    const ToolSet toolSet(root / "toolset", self);
    // A controller that died while its libraries were placed beside the application.
    D3D12StageOptions options;
    options.sessionDirectory = root / "custom-output" / "dead";
    options.sessionsRoot = settings / "sessions";
    options.libraryDirectory = toolSet.capture;
    options.targetDirectory = toolSet.app;
    D3D12Stage stage(options);
    stage.Begin();
    const auto live = Invoke({"doctor", "desktop", "--quiet", "--settings-dir", settings.u8string()});
    CHECK(live.document["result"]["d3d12_active_claims"].size() == 1);
    CHECK(live.document["result"]["d3d12_pending_restorations"].empty());
    const auto activeRestore = Invoke({"capture", "restore", "--session", options.sessionDirectory.u8string(), "--quiet", "--settings-dir", settings.u8string()});
    CHECK(activeRestore.exit == cli::kFailed && activeRestore.document["error"]["code"] == "active_session");
    for (const auto& path : {stage.Journal(), toolSet.app / ".gfxrecon-d3d12-stage" / "claim.json"}) {
        Json journal;
        { std::ifstream in(path, std::ios::binary); in >> journal; }
        journal["owner_pid"] = 0;
        Write(path, journal.dump(2));
    }
    const auto doctor = Invoke({"doctor", "desktop", "--quiet", "--settings-dir", settings.u8string()});
    CHECK(doctor.exit == cli::kOk);
    const auto& pending = doctor.document["result"]["d3d12_pending_restorations"];
    CHECK(pending.size() == 1);
    CHECK(pending[0]["directory"] == fs::weakly_canonical(toolSet.app).u8string());
    CHECK(pending[0]["journal"] == stage.Journal().u8string());
    CHECK(pending[0]["files"] == std::vector<std::string>({"d3d12.dll", "d3d12_capture.dll", "dxgi.dll"}));
    CHECK(pending[0]["owner_running"] == false);
    // The report does not touch the application directory.
    CHECK(toolSet.ApplicationNames().size() == 6);
    const auto restored = Invoke({"capture", "restore", "--session", stage.Journal().u8string(), "--quiet", "--settings-dir", settings.u8string()});
    CHECK(restored.exit == cli::kOk && restored.document["result"]["restored"] == true);
    CHECK(toolSet.ApplicationNames() == std::vector<std::string>({"data.bin", "game.exe"}));
    const auto after = Invoke({"doctor", "desktop", "--quiet", "--settings-dir", settings.u8string()});
    CHECK(after.document["result"]["d3d12_pending_restorations"].empty());
}

void UnknownApiUsage(const fs::path& base, const std::string& self) {
    const auto root = base / "usage";
    fs::remove_all(root);
    const auto settings = root / "settings";
    fs::create_directories(settings);
    const ToolSet toolSet(root / "toolset", self);
    const auto result = Run({"capture", "desktop", "--api", "bogus", "--exe", toolSet.Game().u8string(),
                             "--quiet", "--settings-dir", settings.u8string()});
    CHECK(result.exit == cli::kUsage);
    const auto* failed = Find(result, "capture_failed");
    CHECK(failed && (*failed)["error"]["code"] == "usage");
    const auto message = (*failed)["error"]["message"].get<std::string>();
    CHECK(message.find("opengl") != std::string::npos && message.find("vulkan") != std::string::npos &&
          message.find("d3d12") != std::string::npos);
    CHECK(!Find(result, "armed") && toolSet.ApplicationNames() == std::vector<std::string>({"data.bin", "game.exe"}));
}

// Runs the controller directly against a fake application.
struct ControllerRun {
    Stream result;
    std::shared_ptr<FakeApplication> fake;
    fs::path out;
};
ControllerRun RunController(const fs::path& root, const ToolSet& toolSet, const gfx::ToolMap& tools,
                            const FakeApplication::Script& script, const std::function<void(const Json&)>& onEvent,
                            bool closeApp = false) {
    ControllerRun run;
    run.out = root / "session";
    std::atomic_bool cancel{false};
    cli::Context context;
    context.settingsDir = root / "settings";
    fs::create_directories(context.settingsDir);
    context.tools = tools;
    context.timeout = 5s;
    context.cancel = &cancel;
    context.d3d12Launch = [&run, script](const ProcessRequest& request) -> std::unique_ptr<D3D12Target> {
        run.fake = std::make_shared<FakeApplication>(request, script);
        run.fake->StartAutonomous();
        return std::make_unique<Forwarder>(run.fake);
    };
    cli::Args args;
    args.values["api"] = {"d3d12"};
    args.values["exe"] = {toolSet.Game().u8string()};
    args.values["out"] = {run.out.u8string()};
    args.values["frames"] = {"3"};
    args.values["arg"] = {"--rhi=d3d12", "scene one"};
    if (closeApp) args.values["close-app"] = {"true"};
    Watchdog watchdog(cancel, 20s);
    run.result.exit = cli::DesktopSession(context, args, [&](const Json& event) {
        run.result.events.push_back(event);
        if (onEvent) onEvent(event);
    });
    watchdog.Stop();
    CHECK(!watchdog.Fired());
    return run;
}

void OnDemandBurst(const fs::path& base, const std::string& self) {
    const auto root = base / "on-demand";
    fs::remove_all(root);
    const ToolSet toolSet(root / "toolset", self);
    const auto inbox = root / "session" / "requests";
    const auto stop = root / "session" / "stop";
    size_t completed = 0;
    const auto run = RunController(root, toolSet, toolSet.Map(), {}, [&](const Json& event) {
        const auto name = event.value("event", std::string{});
        if (name == "armed") Write(inbox / "first.json", "{}");
        else if (name == "capture_complete" && ++completed == 1) Write(inbox / "second.json", "{}");
        else if (name == "capture_complete") Write(stop, "stop");
    });
    const auto& events = run.result.events;
    CHECK(run.result.exit == cli::kOk);
    CHECK(events.size() == 6);
    for (const auto& event : events) {
        CHECK(event["schema"] == "gfxrecon-desktop-session/1" && event["api"] == "d3d12");
        CHECK(event["session"] == run.out.u8string());
    }
    const auto& armed = events[0];
    CHECK(armed["event"] == "armed" && armed["status"] == "ready");
    CHECK(armed["requests"] == inbox.u8string() && armed["stop_file"] == stop.u8string());
    CHECK(armed["frames_per_capture"] == 3 && armed["launcher_pid"] == 4242);
    const std::vector<std::string> ids = {"first", "second"};
    for (size_t i = 0; i < 2; ++i) {
        const auto& recording = events[1 + 2 * i];
        CHECK(recording["event"] == "recording" && recording["status"] == "recording");
        CHECK(recording["request_id"] == ids[i] && recording["frames"] == 3);
        const auto& complete = events[2 + 2 * i];
        CHECK(complete["event"] == "capture_complete" && complete["status"] == "complete" && complete["request_id"] == ids[i]);
        const auto path = fs::u8path(complete["capture_path"].get<std::string>());
        CHECK(path.is_absolute() && fs::is_regular_file(path));
        CHECK(path == run.out / "captures" / ("capture-" + std::to_string(i + 1) + ".gfxr"));
        CHECK(complete["sha256"] == Sha256File(path));
        const auto first = 41 + 10 * static_cast<uint64_t>(i);
        const Json expectedRange{{"first", first}, {"last", first + 2}, {"count", 3}};
        CHECK(complete["frame_range"] == expectedRange);
    }
    const auto& ended = events[5];
    CHECK(ended["event"] == "session_ended" && ended["status"] == "complete" && ended["reason"] == "stopped");
    CHECK(ended["game_running"] == true && ended["close_app"] == false);
    // The application kept running, received its literal arguments and the application
    // directory is back to what it was.
    CHECK(run.fake && run.fake->Running());
    CHECK(run.fake->Request().arguments == std::vector<std::string>({"--rhi=d3d12", "scene one"}));
    CHECK(run.fake->Request().environment.at("GFXRECON_CAPTURE_TRIGGER_FRAMES") == "3");
    CHECK(toolSet.ApplicationNames() == std::vector<std::string>({"data.bin", "game.exe"}));
    CHECK(ReadD3D12StageJournal(run.out / kD3D12StageJournalName).restored);
}

void ControllerFailures(const fs::path& base, const std::string& self) {
    // The application exits while a burst is being recorded.
    {
        const auto root = base / "exit-while-recording";
        fs::remove_all(root);
        const ToolSet toolSet(root / "toolset", self);
        FakeApplication::Script script;
        script.exitWhileRecording = true;
        const auto inbox = root / "session" / "requests";
        const auto run = RunController(root, toolSet, toolSet.Map(), script, [&](const Json& event) {
            if (event.value("event", std::string{}) == "armed") Write(inbox / "first.json", "{}");
        });
        ExpectExit(run.result, cli::kFailed, "exit while recording");
        CHECK(Count(run.result, "capture_complete") == 0 && Count(run.result, "armed") == 1);
        const auto* failed = Find(run.result, "capture_failed");
        CHECK(failed && (*failed)["request_id"] == "first" && (*failed)["status"] == "failed");
        CHECK((*failed)["error"]["message"].get<std::string>().find("exited while recording") != std::string::npos);
        const auto* ended = Find(run.result, "session_ended");
        CHECK(ended && (*ended)["status"] == "failed" && (*ended)["game_running"] == false);
        CHECK(!fs::exists(run.out / "captures")); // the partial file is kept out of the published captures
        CHECK(toolSet.ApplicationNames() == std::vector<std::string>({"data.bin", "game.exe"}));
    }
    // A library name already in the application directory: nothing is placed and the
    // refusal names the conflict.
    {
        const auto root = base / "name-conflict";
        fs::remove_all(root);
        const ToolSet toolSet(root / "toolset", self);
        Write(toolSet.app / "d3d12.dll", "the application's own library");
        const auto before = toolSet.ApplicationNames();
        const auto run = RunController(root, toolSet, toolSet.Map(), {}, {});
        ExpectExit(run.result, cli::kFailed, "name conflict");
        CHECK(Count(run.result, "armed") == 0);
        const auto* failed = Find(run.result, "capture_failed");
        CHECK(failed && (*failed)["error"]["code"] == "name_conflict");
        CHECK((*failed)["error"]["message"].get<std::string>().find("d3d12.dll") != std::string::npos);
        CHECK(toolSet.ApplicationNames() == before);
        CHECK(Read(toolSet.app / "d3d12.dll") == "the application's own library");
        CHECK(!run.fake); // nothing was launched
    }
    // A tool set that is not available is refused before a session directory exists.
    {
        const auto root = base / "unavailable";
        fs::remove_all(root);
        const ToolSet toolSet(root / "toolset", self);
        const auto run = RunController(root, toolSet, {}, {}, {});
        ExpectExit(run.result, cli::kMissingTool, "unavailable tool set");
        const auto* failed = Find(run.result, "capture_failed");
        CHECK(failed && (*failed)["error"]["code"] == "missing_tool");
        CHECK(!failed->contains("session"));
        CHECK(!fs::exists(run.out));
        CHECK(toolSet.ApplicationNames() == std::vector<std::string>({"data.bin", "game.exe"}));
    }
    // A duplicate request id is refused without ending the session.
    {
        const auto root = base / "duplicate-request";
        fs::remove_all(root);
        const ToolSet toolSet(root / "toolset", self);
        const auto inbox = root / "session" / "requests";
        const auto stop = root / "session" / "stop";
        size_t completed = 0;
        const auto run = RunController(root, toolSet, toolSet.Map(), {}, [&](const Json& event) {
            const auto name = event.value("event", std::string{});
            if (name == "armed") Write(inbox / "first.json", "{}");
            else if (name == "capture_complete" && ++completed == 1) Write(inbox / "first.json", "{}");
            else if (name == "capture_failed") Write(stop, "stop");
        });
        ExpectExit(run.result, cli::kOk, "duplicate request");
        CHECK(Count(run.result, "capture_complete") == 1);
        const auto* failed = Find(run.result, "capture_failed");
        CHECK(failed && (*failed)["request_id"] == "first" && (*failed)["error"]["code"] == "duplicate_request_id");
        CHECK(toolSet.ApplicationNames() == std::vector<std::string>({"data.bin", "game.exe"}));
    }
}

void UnsupportedHost(const fs::path& base, const std::string& self) {
    const auto root = base / "unsupported-host";
    fs::remove_all(root);
    const ToolSet toolSet(root / "toolset", self);
    const auto out = root / "session";
    const auto result = Run({"capture", "desktop", "--api", "d3d12", "--exe", toolSet.Game().u8string(),
                             "--out", out.u8string(), "--quiet", "--settings-dir", (root / "settings").u8string()});
#if !defined(_WIN32)
    // A host that is not Windows: unsupported_platform with exit code 4, and no
    // session directory is created.
    CHECK(result.exit == 4);
    const auto* failed = Find(result, "capture_failed");
    CHECK(failed && (*failed)["error"]["code"] == "unsupported_platform");
    CHECK(!failed->contains("session"));
    CHECK(!fs::exists(out));
#endif
    CHECK(toolSet.ApplicationNames() == std::vector<std::string>({"data.bin", "game.exe"}));
}
} // namespace

void RunD3D12DesktopCliTests(const std::filesystem::path& dir, const std::string& self) {
    const auto base = dir / "d3d12-desktop-cli";
    fs::remove_all(base);
    fs::create_directories(base / "cwd");
    const WorkingDirectory working(base / "cwd");
    Group("doctor desktop and describe", [&] { DoctorAndDescribe(base, self); });
    Group("pending restoration report", [&] { PendingRestorationReport(base, self); });
    Group("unknown API usage error", [&] { UnknownApiUsage(base, self); });
    Group("on-demand burst from the controller", [&] { OnDemandBurst(base, self); });
    Group("controller failure paths", [&] { ControllerFailures(base, self); });
    Group("unsupported host", [&] { UnsupportedHost(base, self); });
    std::error_code ignored;
    fs::remove_all(base, ignored);
    std::cout << "D3D12 desktop CLI checks passed\n";
}
} // namespace gfx::tests
