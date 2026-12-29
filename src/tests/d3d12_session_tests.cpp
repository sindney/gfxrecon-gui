// D3D12 capture session: log-completion and failure paths with a fake process and
// a fake capture-library log. No device, no capture library and no real executable.
#include "tests/d3d12_fake_capture.h"

namespace gfx::tests {
namespace {
using namespace gfx::tests::d3d12fake;
void Group(const char* name, const std::function<void()>& body) {
    std::cout << "  session: " << name << std::endl;
    body();
}

void OnDemandCompletion(const fs::path& base) {
    Fixture f(base, "on-demand");
    D3D12CaptureSession session(f.Options({}));
    CHECK(f.ApplicationNames() == std::vector<std::string>({".gfxrecon-d3d12-stage", "d3d12.dll", "d3d12_capture.dll", "data.bin", "dxgi.dll", "game.exe"}));
    const auto& request = f.fake->Request();
    // The session hands the application its literal arguments and working directory.
    CHECK(request.executable == (f.application / "game.exe").u8string());
    CHECK(request.arguments == std::vector<std::string>({"--rhi=d3d12", "a b"}));
    CHECK(request.workingDirectory == f.application.u8string());
    // Capture environment is confined to the child and configures an on-demand burst.
    CHECK(request.environment.at("GFXRECON_CAPTURE_TRIGGER") == "GFXRECON_GUI");
    CHECK(request.environment.at("GFXRECON_CAPTURE_TRIGGER_FRAMES") == "3");
    CHECK(request.environment.at("GFXRECON_CAPTURE_TRIGGER_BOUNDARY") == "frames");
    CHECK(request.environment.at("GFXRECON_CAPTURE_FRAMES").empty());
    CHECK(request.environment.at("GFXRECON_QUIT_AFTER_CAPTURE_FRAMES") == "false");
    CHECK(request.environment.at("GFXRECON_LOG_FILE") == (f.session / "layer.log").u8string());
    CHECK(request.environment.at("GFXRECON_CAPTURE_FILE") == (f.session / "capture.gfxr").u8string());
    CHECK(request.environment.at("GFXRECON_CAPTURE_FILE_TIMESTAMP") == "false");
    CHECK(session.State().phase == D3D12Phase::Starting && session.State().pid == 4242);
    CHECK(!session.Capture()); // not armed yet

    CHECK(f.Run(session, [](const auto& s) { return s.phase == D3D12Phase::Armed; }));
    CHECK(session.State().running && !session.State().recording && session.State().captures.empty());
    CHECK(session.Capture());
    CHECK(session.State().phase == D3D12Phase::Triggering);
    CHECK(!session.Capture()); // a second request while one is pending is refused
    CHECK(f.fake->Triggered());
    // Nothing is published before the capture library reports that recording started.
    CHECK(f.Run(session, [](const auto& s) { return s.recording; }));
    CHECK(session.State().captures.empty() && session.State().phase == D3D12Phase::Recording);
    CHECK(f.Run(session, [](const auto& s) { return !s.captures.empty(); }));
    const auto state = session.State();
    CHECK(state.captures.size() == 1);
    const auto& capture = state.captures[0];
    CHECK(capture.path == f.session / "captures" / "capture-1.gfxr" && fs::is_regular_file(capture.path));
    CHECK(capture.sha256 == Sha256File(capture.path));
    CHECK(capture.firstFrame == 41 && capture.lastFrame == 43); // inclusive range of three frames
    CHECK(state.phase == D3D12Phase::Armed && state.running && !state.recording);
    CHECK(!f.fake->Triggered()); // the event was reset when the burst finished
    CHECK(fs::is_regular_file(f.session / "captures" / "capture-1.json"));
    CHECK(!fs::exists(f.session / "captures" / "capture-1.gfxr.partial"));

    // The application keeps running and accepts a second request.
    CHECK(session.Capture());
    CHECK(f.Run(session, [](const auto& s) { return s.captures.size() == 2; }));
    CHECK(session.State().captures[1].path == f.session / "captures" / "capture-2.gfxr");
    CHECK(session.State().captures[1].firstFrame == 51 && session.State().captures[1].lastFrame == 53);
    CHECK(f.fake->Running());

    // Ending the session restores the application directory and leaves the app running.
    const auto restore = session.End(false);
    CHECK(restore.restored && restore.removed.size() == 3 && restore.pending.empty());
    CHECK(f.ApplicationNames() == kClean);
    CHECK(session.State().phase == D3D12Phase::Ended && session.State().directoryRestored);
    CHECK(session.State().pendingRestoration.empty() && session.State().running);
    CHECK(session.End(false).restored); // a second End is harmless
}

void ScheduledCompletion(const fs::path& base) {
    FakeApplication::Script script;
    script.exitAfterRecording = true; // the layer closes the application once the ranges are done
    {
        Fixture f(base, "scheduled");
        auto options = f.Options(script);
        options.mode = D3D12SessionMode::Scheduled;
        options.frames = "5-7";
        D3D12CaptureSession session(options);
        const auto& request = f.fake->Request();
        CHECK(request.environment.at("GFXRECON_CAPTURE_FRAMES") == "5-7");
        CHECK(request.environment.at("GFXRECON_QUIT_AFTER_CAPTURE_FRAMES") == "true");
        CHECK(request.environment.at("GFXRECON_CAPTURE_TRIGGER").empty());
        CHECK(request.environment.at("GFXRECON_CAPTURE_TRIGGER_FRAMES").empty());
        CHECK(!session.Capture()); // on-demand requests are refused in scheduled mode
        CHECK(f.Run(session, [](const auto& s) { return s.phase == D3D12Phase::Ended; }));
        const auto state = session.State();
        CHECK(state.phase == D3D12Phase::Ended && !state.running);
        CHECK(state.captures.size() == 1 && state.captures[0].firstFrame == 5 && state.captures[0].lastFrame == 7);
        CHECK(state.directoryRestored && state.pendingRestoration.empty());
        CHECK(f.ApplicationNames() == kClean);
        // The capture library's own file stays in the session directory.
        CHECK(fs::is_regular_file(f.session / "capture_frames_5_through_7.gfxr"));
        CHECK(fs::is_regular_file(f.session / "captures" / "capture-1.gfxr"));
        CHECK(session.End(true).restored);
    }
    {
        // The blocking wrapper closes the application and restores the directory.
        Fixture f(base, "scheduled-blocking");
        auto options = f.Options(script, true);
        options.mode = D3D12SessionMode::Scheduled;
        options.frames = "5-7";
        const auto result = CaptureD3D12Scheduled(options);
        CHECK(result.failure.empty());
        CHECK(result.captures.size() == 1 && result.captures[0].firstFrame == 5 && result.captures[0].lastFrame == 7);
        CHECK(result.restore.restored && f.ApplicationNames() == kClean);
        CHECK(!f.fake->Running());
    }
    {
        // A single-frame range and a two-range schedule.
        Fixture f(base, "scheduled-multi");
        auto options = f.Options(script);
        options.mode = D3D12SessionMode::Scheduled;
        options.frames = "3,5-6";
        D3D12CaptureSession session(options);
        CHECK(f.Run(session, [](const auto& s) { return s.captures.size() == 1; }));
        CHECK(session.State().captures[0].firstFrame == 3 && session.State().captures[0].lastFrame == 3);
        CHECK(session.State().running && session.State().phase == D3D12Phase::Armed); // the second range is still to come
        CHECK(fs::is_regular_file(f.session / "capture_frame_3.gfxr"));
        CHECK(f.Run(session, [](const auto& s) { return s.phase == D3D12Phase::Ended; }));
        CHECK(session.State().captures.size() == 2);
        CHECK(session.State().captures[1].firstFrame == 5 && session.State().captures[1].lastFrame == 6);
        CHECK(!session.State().running && f.ApplicationNames() == kClean);
    }
    {
        // A scheduled session whose application does not close itself is closed by the session.
        Fixture f(base, "scheduled-stays-open");
        auto options = f.Options({});
        options.mode = D3D12SessionMode::Scheduled;
        options.frames = "1-2";
        D3D12CaptureSession session(options);
        CHECK(f.Run(session, [](const auto& s) { return s.phase == D3D12Phase::Ended; }));
        CHECK(session.State().captures.size() == 1 && !session.State().running);
        CHECK(session.State().detail.find("closed") != std::string::npos);
        CHECK(f.ApplicationNames() == kClean);
    }
    {
        // A range that ends on another frame than requested is not published.
        Fixture f(base, "scheduled-wrong-end");
        FakeApplication::Script wrong = script;
        wrong.wrongRangeEnd = true;
        auto options = f.Options(wrong);
        options.mode = D3D12SessionMode::Scheduled;
        options.frames = "1-2";
        D3D12CaptureSession session(options);
        CHECK(f.Run(session, [](const auto& s) { return s.phase == D3D12Phase::Failed; }));
        CHECK(session.State().detail.find("instead of the requested") != std::string::npos);
        CHECK(session.State().captures.empty() && !fs::exists(f.session / "captures"));
        CHECK(f.ApplicationNames() == kClean);
    }
    {
        // Malformed ranges are refused before anything is staged.
        Fixture f(base, "scheduled-invalid");
        auto options = f.Options(script);
        options.mode = D3D12SessionMode::Scheduled;
        options.frames = "7-5";
        bool refused = false;
        try { D3D12CaptureSession session(options); } catch (const std::runtime_error&) { refused = true; }
        CHECK(refused && f.ApplicationNames() == kClean && !f.fake);
    }
}

void FailurePaths(const fs::path& base) {
    // The application exits while a burst is being recorded.
    {
        Fixture f(base, "exit-while-recording");
        FakeApplication::Script script;
        script.exitWhileRecording = true;
        D3D12CaptureSession session(f.Options(script));
        CHECK(f.Run(session, [](const auto& s) { return s.phase == D3D12Phase::Armed; }));
        CHECK(session.Capture());
        CHECK(f.Run(session, [](const auto& s) { return s.phase == D3D12Phase::Failed; }));
        const auto state = session.State();
        CHECK(state.phase == D3D12Phase::Failed && state.detail.find("exited while recording") != std::string::npos);
        CHECK(state.captures.empty()); // the partial file is not published
        CHECK(!fs::exists(f.session / "captures" / "capture-1.gfxr"));
        CHECK(state.detail.find((f.session / "layer.log").u8string()) != std::string::npos);
        CHECK(state.directoryRestored && f.ApplicationNames() == kClean);
        CHECK(!f.fake->Running()); // the session closed the application it launched
    }
    // The capture library never reports the start of recording.
    {
        Fixture f(base, "never-starts");
        FakeApplication::Script script;
        script.recordOnTrigger = false;
        D3D12CaptureSession session(f.Options(script));
        CHECK(f.Run(session, [](const auto& s) { return s.phase == D3D12Phase::Armed; }));
        CHECK(session.Capture());
        CHECK(f.Run(session, [](const auto& s) { return s.phase == D3D12Phase::Failed; }));
        const auto state = session.State();
        CHECK(state.phase == D3D12Phase::Failed && state.detail.find("did not report a recording start") != std::string::npos);
        CHECK(state.detail.find((f.session / "layer.log").u8string()) != std::string::npos);
        CHECK(state.captures.empty() && state.directoryRestored && f.ApplicationNames() == kClean);
        CHECK(!f.fake->Running());
    }
    // The capture library never becomes ready.
    {
        Fixture f(base, "never-ready");
        FakeApplication::Script script;
        script.neverReady = true;
        D3D12CaptureSession session(f.Options(script));
        CHECK(f.Run(session, [](const auto& s) { return s.phase == D3D12Phase::Failed; }));
        CHECK(session.State().detail.find("did not report ready") != std::string::npos);
        CHECK(session.State().captures.empty() && session.State().directoryRestored && f.ApplicationNames() == kClean);
    }
    // The application exits before the capture library is ready.
    {
        Fixture f(base, "exit-before-ready");
        FakeApplication::Script script;
        script.exitBeforeReady = true;
        D3D12CaptureSession session(f.Options(script));
        CHECK(f.Run(session, [](const auto& s) { return s.phase == D3D12Phase::Failed; }));
        CHECK(session.State().detail.find("exited before the capture library became ready") != std::string::npos);
        CHECK(session.State().directoryRestored && f.ApplicationNames() == kClean);
    }
    // A recording that never closes is not published, by timeout or by End.
    {
        Fixture f(base, "never-finishes");
        FakeApplication::Script script;
        script.finish = false;
        script.finishOnStop = false;
        D3D12CaptureSession session(f.Options(script));
        CHECK(f.Run(session, [](const auto& s) { return s.phase == D3D12Phase::Armed; }));
        CHECK(session.Capture());
        CHECK(f.Run(session, [](const auto& s) { return s.recording; }));
        const auto restore = session.End(true);
        CHECK(restore.restored && f.ApplicationNames() == kClean);
        CHECK(session.State().captures.empty() && !session.State().recording);
        CHECK(!fs::exists(f.session / "captures" / "capture-1.gfxr"));
    }
    // A manual recording ends at a frame boundary when the trigger is reset.
    {
        Fixture f(base, "manual-stop");
        FakeApplication::Script script;
        script.finish = false; // records until stopped
        D3D12CaptureSession session(f.Options(script));
        CHECK(f.Run(session, [](const auto& s) { return s.phase == D3D12Phase::Armed; }));
        CHECK(session.Capture());
        CHECK(f.Run(session, [](const auto& s) { return s.recording; }));
        session.StopCapture();
        CHECK(!f.fake->Triggered());
        CHECK(f.Run(session, [](const auto& s) { return !s.captures.empty(); }));
        CHECK(session.State().phase == D3D12Phase::Armed && f.fake->Running());
        CHECK(session.End(false).restored);
    }
    // A finished recording with an empty file is not published.
    {
        Fixture f(base, "empty-capture");
        FakeApplication::Script script;
        script.emptyCapture = true;
        D3D12CaptureSession session(f.Options(script));
        CHECK(f.Run(session, [](const auto& s) { return s.phase == D3D12Phase::Armed; }));
        CHECK(session.Capture());
        CHECK(f.Run(session, [](const auto& s) { return s.phase == D3D12Phase::Failed; }));
        CHECK(session.State().detail.find("empty") != std::string::npos);
        CHECK(session.State().captures.empty() && !fs::exists(f.session / "captures" / "capture-1.gfxr"));
        CHECK(f.ApplicationNames() == kClean);
    }
    // A finished recording reported outside the session directory is refused.
    {
        Fixture f(base, "escaped-capture");
        FakeApplication::Script script;
        script.escapeSession = true;
        D3D12CaptureSession session(f.Options(script));
        CHECK(f.Run(session, [](const auto& s) { return s.phase == D3D12Phase::Armed; }));
        CHECK(session.Capture());
        CHECK(f.Run(session, [](const auto& s) { return s.phase == D3D12Phase::Failed; }));
        CHECK(session.State().detail.find("escaped its session directory") != std::string::npos);
        CHECK(session.State().captures.empty() && !fs::exists(f.session / "captures"));
        // The stray file is not one of the three staged names, so the session leaves it alone.
        CHECK(f.ApplicationNames() == std::vector<std::string>({"data.bin", "escaped.gfxr", "game.exe"}));
    }
    // A finished recording without a frame report is not published.
    {
        Fixture f(base, "no-frame-report");
        FakeApplication::Script script;
        script.noFrameReport = true;
        D3D12CaptureSession session(f.Options(script));
        CHECK(f.Run(session, [](const auto& s) { return s.phase == D3D12Phase::Armed; }));
        CHECK(session.Capture());
        CHECK(f.Run(session, [](const auto& s) { return s.phase == D3D12Phase::Failed; }));
        CHECK(session.State().detail.find("did not report the frame range") != std::string::npos);
        CHECK(session.State().captures.empty() && !fs::exists(f.session / "captures" / "capture-1.gfxr"));
        CHECK(f.ApplicationNames() == kClean);
    }
    // Conflicting settings started recording at launch; an on-demand session refuses it.
    {
        Fixture f(base, "recording-at-launch");
        FakeApplication::Script script;
        script.startOnLaunch = true;
        D3D12CaptureSession session(f.Options(script));
        CHECK(f.Run(session, [](const auto& s) { return s.phase == D3D12Phase::Failed; }));
        CHECK(session.State().detail.find("started recording at launch") != std::string::npos);
        CHECK(session.State().captures.empty() && f.ApplicationNames() == kClean);
    }
    // A recording that starts after arming without a request is refused as well.
    {
        Fixture f(base, "recording-without-request");
        D3D12CaptureSession session(f.Options({}));
        CHECK(f.Run(session, [](const auto& s) { return s.phase == D3D12Phase::Armed; }));
        f.fake->StartUnrequested();
        CHECK(f.Run(session, [](const auto& s) { return s.phase == D3D12Phase::Failed; }));
        CHECK(session.State().detail.find("without a capture request") != std::string::npos);
        CHECK(session.State().captures.empty() && !fs::exists(f.session / "captures"));
        CHECK(f.ApplicationNames() == kClean);
    }
}

void StagingRefusals(const fs::path& base) {
    // A library name already present: the session does not start and places nothing.
    {
        Fixture f(base, "name-conflict");
        Write(f.application / "d3d12.dll", "the application's own library");
        const auto before = f.ApplicationNames();
        bool refused = false;
        try { D3D12CaptureSession session(f.Options({})); } catch (const D3D12StageError& error) { refused = error.code() == "name_conflict"; }
        CHECK(refused);
        CHECK(f.ApplicationNames() == before);
        CHECK(f.SessionNames().empty() && !f.fake); // nothing was journalled and nothing was launched
    }
    // A launch that fails removes what was staged.
    {
        Fixture f(base, "launch-fails");
        auto options = f.Options({});
        options.launch = [](const ProcessRequest&) -> std::unique_ptr<D3D12Target> { throw std::runtime_error("launch refused"); };
        bool refused = false;
        std::string message;
        try { D3D12CaptureSession session(options); } catch (const std::runtime_error& error) { refused = true; message = error.what(); }
        CHECK(refused && message.find("launch refused") != std::string::npos);
        CHECK(f.ApplicationNames() == kClean);
        CHECK(ReadD3D12StageJournal(f.session / kD3D12StageJournalName).restored);
    }
    // A missing executable or working directory is refused before anything is staged.
    const std::vector<std::pair<std::string, std::function<void(D3D12SessionOptions&)>>> invalid{
        {"missing-executable", [](D3D12SessionOptions& o) { o.process.executable = (fs::u8path(o.process.executable).parent_path() / "missing.exe").u8string(); }},
        {"missing-working-directory", [](D3D12SessionOptions& o) { o.process.workingDirectory = (fs::u8path(o.process.executable).parent_path() / "nowhere").u8string(); }}};
    for (const auto& [name, mutate] : invalid) {
        Fixture f(base, name);
        auto options = f.Options({});
        mutate(options);
        bool refused = false;
        try { D3D12CaptureSession session(options); } catch (const std::runtime_error&) { refused = true; }
        CHECK(refused);
        CHECK(f.ApplicationNames() == kClean && f.SessionNames().empty() && !f.fake);
    }
    // The application still holds a library at End: the session reports a pending
    // restoration, and the same journal restores the directory once it is released.
    {
        Fixture f(base, "held-at-end");
        D3D12CaptureSession session(f.Options({}));
        f.fake->HoldLibraries();
#ifdef _WIN32
        const auto restore = session.End(true);
        CHECK(!restore.restored && restore.pending.size() == 3 && restore.removed.empty());
        CHECK(session.State().pendingRestoration.find("d3d12.dll") != std::string::npos);
        CHECK(f.ApplicationNames().size() == 6);
        CHECK(!ReadD3D12StageJournal(session.Stage().Journal()).restored);
        f.fake->ReleaseLibraries();
        const auto finished = RestoreD3D12Journal(session.Stage().Journal());
        CHECK(finished.restored && finished.removed.size() == 3);
#else
        // POSIX unlinks an open file, so the directory is restored immediately.
        CHECK(session.End(true).restored);
        f.fake->ReleaseLibraries();
#endif
        CHECK(f.ApplicationNames() == kClean);
    }
}
} // namespace

void RunD3D12SessionTests(const std::filesystem::path& dir) {
    const auto base = dir / "d3d12-session";
    fs::create_directories(base);
    Group("on-demand burst completion", [&] { OnDemandCompletion(base); });
    Group("scheduled frame range completion", [&] { ScheduledCompletion(base); });
    Group("failure paths", [&] { FailurePaths(base); });
    Group("staging refusals and restoration", [&] { StagingRefusals(base); });
    std::error_code ignored;
    fs::remove_all(base, ignored);
    std::cout << "D3D12 capture session checks passed\n";
}
} // namespace gfx::tests
