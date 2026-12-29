#include "gui/workspace.h"
#include "platform/dialogs.h"
#include "core/d3d12_capability.h"
#include "core/log.h"

#include <misc/cpp/imgui_stdlib.h>
#include <fstream>
#include <algorithm>

namespace gfx {
void Workspace::RequestCapture() {
    showCapture_=true;captureError_.clear();
    if(CaptureTargetLocked())return;
    if(!Busy())SelectCaptureDevice(true);captureSelectFirst_=true;
#ifdef IMGUI_TEMPLATE_TESTS
    if(captureUiFixture_)return;
#endif
    captureDiscoverPending_=ToolAvailable("adb");
}
bool Workspace::CaptureTargetLocked()const{
    const auto state=LiveState();
    return captureInProgress_||(state&&(state->commandPending||state->gameRunning||(state->phase!=LivePhase::Ended&&state->phase!=LivePhase::Failed)));
}
bool Workspace::DesktopOpenGlCapture() const {
#ifdef __APPLE__
    return captureMode_ == 1;
#else
    return captureMode_ == 1 && captureDesktopApi_ == 1;
#endif
}
bool Workspace::DesktopD3D12Capture() const {
#ifdef _WIN32
    return captureMode_ == 1 && captureDesktopApi_ == 2;
#else
    return false;
#endif
}
LiveCaptureState Workspace::D3D12LiveState() const {
    LiveCaptureState state;
    if (d3d12Ending_) {
        state.phase = LivePhase::Stopping;
        state.commandPending = state.endingSession = true;
        state.detail = "Closing the application and restoring staged libraries";
        state.captures = completedCaptures_;
        return state;
    }
    const auto& dx = d3d12State_;
    switch (dx.phase) {
    case D3D12Phase::Starting: state.phase = LivePhase::Starting; break;
    case D3D12Phase::Armed: state.phase = LivePhase::Armed; break;
    case D3D12Phase::Triggering: state.phase = LivePhase::Triggering; break;
    case D3D12Phase::Recording: state.phase = LivePhase::Recording; break;
    case D3D12Phase::Ended: state.phase = dx.pendingRestoration.empty() ? LivePhase::Ended : LivePhase::Failed; break;
    case D3D12Phase::Failed: state.phase = LivePhase::Failed; break;
    }
    state.commandPending = d3d12Action_ != D3D12Action::None || d3d12TriggerPending_;
    state.detail = dx.pendingRestoration.empty() ? dx.detail : dx.pendingRestoration;
    state.gameRunning = dx.running;
    state.launcherPid = dx.pid;
    for (const auto& capture : dx.captures) state.captures.push_back(capture.path);
    return state;
}
bool Workspace::CaptureSessionActive() const {
    if (d3d12Capture_) return CaptureTargetLocked();
    return (liveCapture_ && liveCapture_->Active()) || glesSession_.has_value();
}
void Workspace::EndCaptureSession(bool closeGame) {
    if (d3d12Capture_) {
        if (Busy() || d3d12Ending_) return;
        completedCaptures_ = D3D12LiveState().captures;
        d3d12Ending_ = true;
        d3d12Action_ = D3D12Action::End;
    } else if (liveCapture_) liveCapture_->End(closeGame);
    else if (glesSession_) EndGlesCaptureGui(closeGame);
}
void Workspace::StopCaptureRecording() {
    if (d3d12Capture_ && !d3d12Ending_) d3d12Action_ = D3D12Action::Stop;
    else if (liveCapture_) liveCapture_->StopCapture();
}
D3D12SessionOptions Workspace::D3D12Options() const {
    D3D12SessionOptions options;
    options.directory = captureSession_;
    options.sessionsRoot = sessionsDir_;
    options.libraryDirectory = std::filesystem::u8path(tools_.at("d3d12_capture"));
    options.process.executable = std::filesystem::absolute(std::filesystem::u8path(captureExecutable_)).u8string();
    options.process.arguments = SplitProcessArguments(windowsArguments_);
    options.process.workingDirectory = captureWorkingDirectory_;
    options.burstFrames = captureStyle_ == 0 ? static_cast<uint32_t>(captureLength_) : 0;
    options.frames = captureFrames_;
    return options;
}
void Workspace::SelectCaptureDevice(bool first){
    if(CaptureTargetLocked()||(!first&&captureMode_==1)||DesktopOpenGlCapture())return;
    const auto ready=[&](const AndroidDevice& d){return d.state=="device"&&d.serial==captureSerial_;};
    if(!first&&std::any_of(devices_.begin(),devices_.end(),ready))return;
    const auto found=std::find_if(devices_.begin(),devices_.end(),[](const AndroidDevice& d){return d.state=="device";});
    const auto serial=found==devices_.end()?std::string{}:found->serial;
    if(found!=devices_.end())captureMode_=0;
    if(captureSerial_!=serial){captureSerial_=serial;deviceInfo_.reset();captureSetupReady_=false;}
}
void Workspace::PollCaptureSetup(){
#ifdef IMGUI_TEMPLATE_TESTS
    if(captureUiFixture_){captureDiscoverPending_=captureInspectPending_=false;return;}
#endif
    if(Busy()||captureInProgress_)return;
    const auto retryId=ImGui::GetID("##capture-discovery-retry");auto* storage=ImGui::GetStateStorage();
    if(!CaptureTargetLocked()&&captureMode_==0&&captureSerial_.empty()&&ToolAvailable("adb")&&
       ImGui::GetTime()>=storage->GetFloat(retryId,0))captureDiscoverPending_=true;
    if(captureDiscoverPending_){
        storage->SetFloat(retryId,static_cast<float>(ImGui::GetTime()+2));captureDiscoverPending_=false;RefreshDevices();return;
    }
    if(captureInspectPending_){captureInspectPending_=false;CheckCaptureSetup();return;}
    if(captureLaunchPending_&&captureSetupReady_){captureLaunchPending_=false;StartCapture();}
}
namespace {
std::filesystem::path Session(const std::filesystem::path& root) {
    const auto path = root / std::to_string(std::chrono::system_clock::now().time_since_epoch().count());
    if (!std::filesystem::create_directories(path)) throw std::runtime_error("Could not create capture session");
    return path;
}
Json ReadJson(const std::filesystem::path& path) { std::ifstream in(path); return Json::parse(in); }
}
void Workspace::RefreshRecoveries() {
    recoveries_.clear();displayRecoveries_.clear();
    try {
        if (!std::filesystem::is_directory(sessionsDir_)) return;
        for (const auto& directory : std::filesystem::directory_iterator(sessionsDir_)) {
            for(const auto& name:{std::filesystem::path("display-journal.json"),std::filesystem::path("baseline/display-journal.json"),std::filesystem::path("modified/display-journal.json")}){
                const auto display=directory.path()/name;
                if(std::filesystem::is_regular_file(display)&&!ReadJson(display).value("restored",false))displayRecoveries_.push_back(display);
            }
            const auto path = directory.path() / "device-journal.json";
            if (std::filesystem::is_regular_file(path) && !ReadJson(path).value("restored", false)) recoveries_.push_back(path);
        }
    } catch (const std::exception& e) { LOGW("recovery") << e.what(); }
}
void Workspace::CheckCaptureSetup(bool launchAfter) {
    if(Busy()||CaptureSessionActive())return;
    captureLaunchPending_=captureResumeLaunch_=launchAfter;captureSetupReady_=false;captureError_.clear();
    const auto fail=[&](const std::string& issue,const std::string& message){captureSetupIssue_=issue;captureError_=message;captureRepairOpen_=true;captureLaunchPending_=false;};
    const bool gles=captureMode_==0&&captureApi_==1;
    const bool desktopGl=DesktopOpenGlCapture(), d3d12=DesktopD3D12Capture();
    if(!gles&&!desktopGl&&!d3d12&&!ToolAvailable("convert")){fail("tools","Configure the capture converter in Settings.");return;}
    if(captureMode_==0&&!ToolAvailable("adb")){fail("tools","Configure Android Platform-Tools (adb) in Settings.");return;}
    if(gles&&(!ToolAvailable("gles_agent")||!ToolAvailable("apitrace"))){fail("tools","Configure gles_agent and apitrace in Settings > Tools and devices.");return;}
    if(desktopGl&&!ToolAvailable("apitrace")){fail("tools","Configure desktop apitrace in Settings > Tools and devices.");return;}
    if(!desktopGl&&(captureStyle_==0||(gles&&captureStyle_==2))&&(captureLength_<1||captureLength_>1000000)){fail("options","Choose 1 to 1,000,000 frames in recording options.");return;}
    if(!desktopGl&&!gles&&captureStyle_==2)try{ValidateCaptureFrames(captureFrames_);}catch(const std::exception& e){fail("options",e.what());return;}
    const auto tools=tools_;const auto serial=captureSerial_,package=capturePackage_,executable=captureExecutable_;const auto mode=captureMode_,api=captureApi_;
    Start("Checking capture setup",[this,tools,serial,package,executable,mode,api,launchAfter,desktopGl,d3d12]{
        WorkspaceResult r;r.captureProbe=true;r.captureSetupIssue="tools";
        try{
            if(mode==0){
                if(api==1){
                    ReadGlesAgentCapability(std::filesystem::u8path(tools.at("gles_agent")),&cancel_);
                    if(!InspectGlesValidator(tools,&cancel_).available)throw std::runtime_error("The pinned apitrace 14.0 validator is unavailable.");
                }
                r.captureSetupIssue="device";
                if(serial.empty())throw std::runtime_error("Connect and authorize a phone, then refresh devices.");
                const auto target=ResolveReplayTarget(ReplayMode::Android,true,serial,tools.at("adb"),&cancel_);
                AdbConnection adb{tools.at("adb"),target.serial,&cancel_};r.deviceInfo=InspectAndroidDevice(adb);
                if(api==0){
                    r.captureSetupIssue="replay-apk";
                    if(std::find(r.deviceInfo->packages.begin(),r.deviceInfo->packages.end(),"com.lunarg.gfxreconstruct.replay")==r.deviceInfo->packages.end())
                        throw std::runtime_error("Install the compatible replay APK to provide the capture layer.");
                }
                if(launchAfter){
                    r.captureSetupIssue="device";RequireAndroidUnlocked(adb);r.captureSetupIssue="target";
                    if(package.empty()||package.find('.')==std::string::npos||package.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._")!=std::string::npos)
                        throw std::runtime_error("Choose a valid Android package.");
                    adb.Shell({"run-as",package,"id"});
                }
            }else if(d3d12){
                const auto capability = ProbeD3D12Capability(tools, &cancel_);
                if (!capability.available) throw std::runtime_error(capability.reason);
                if (launchAfter && !std::filesystem::is_regular_file(std::filesystem::u8path(executable))) {
                    r.captureSetupIssue = "target";
                    throw std::runtime_error("Choose an existing D3D12 executable.");
                }
            }else if(desktopGl){
                if(launchAfter){r.captureSetupIssue="target";ResolveOpenGlApplication(std::filesystem::u8path(executable));}
            }else{
                if(!std::filesystem::is_regular_file(std::filesystem::u8path(tools.at("layer"))/"VkLayer_gfxreconstruct.json")||
                   !std::filesystem::is_regular_file(std::filesystem::u8path(tools.at("layer"))/"capture-control.json"))
                    throw std::runtime_error("Configure the compatible Windows capture layer in Settings.");
                if(launchAfter&&!std::filesystem::is_regular_file(std::filesystem::u8path(executable))){r.captureSetupIssue="target";throw std::runtime_error("Choose an existing Vulkan executable.");}
            }
            r.captureSetupReady=true;r.captureSetupIssue.clear();r.message="Capture setup ready.";
        }catch(const std::exception& e){r.captureSetupError=e.what();r.message=r.captureSetupError;}
        return r;
    });
}
void Workspace::InstallReplayApk(bool sample) {
    const auto tools = tools_; const auto serial = captureSerial_;
    Start(sample ? "Installing Vulkan sample APK" : "Installing replay APK", [this, tools, serial, sample] {
        const auto target = ResolveReplayTarget(ReplayMode::Android, true, serial, tools.at("adb"), &cancel_);
        AdbConnection adb{tools.at("adb"), target.serial, &cancel_};
        const auto sdk = std::stoi(adb.Shell({"getprop", "ro.build.version.sdk"}));
        std::vector<std::string> args{"install"};
        if (sdk >= 30) args.push_back("--force-queryable");
        args.insert(args.end(), {"-g", "-t", "-r", tools.at(sample ? "test_apk" : "replay_apk")});
        const auto installed = adb.Run(args);
        if (!installed.Success() || installed.output.find("Failure") != std::string::npos)
            throw std::runtime_error("APK installation requires your help. Resolve the reported device prompt or signing conflict before retrying.\n" + installed.output);
        WorkspaceResult r;
        r.deviceInfo = InspectAndroidDevice(adb);
        r.captureSetupReady = std::find(r.deviceInfo->packages.begin(), r.deviceInfo->packages.end(), "com.lunarg.gfxreconstruct.replay") != r.deviceInfo->packages.end();
        r.message = std::string(sample ? "Sample APK installed on " : "Replay APK installed on ") + target.serial; return r;
    });
}
void Workspace::StartCapture() {
    const bool desktopGl = DesktopOpenGlCapture();
    if (!desktopGl && captureStyle_ != 2) { StartLiveCapture(); return; }
    if (HasUnsavedEdits()) { status_ = "Export or revert shader edits before starting a new capture."; return; }
    if (Busy()) return;
    d3d12Capture_.reset();
    liveCapture_.reset(); glesSession_.reset(); liveCaptureDetail_.clear();
    captureInProgress_ = true; captureError_.clear();
    completedCaptures_.clear();
    SetCaptureProgress("Preparing capture");
    captureSession_ = Session(sessionsDir_);
    const auto session = captureSession_;
    if (DesktopD3D12Capture()) {
        auto options = D3D12Options();
        options.progress = [this](const std::string& phase) { SetCaptureProgress(phase); };
        Start("Capturing Direct3D 12 application", [this, options] {
            const auto captured = CaptureD3D12Scheduled(options, &cancel_);
            WorkspaceResult result;
            for (const auto& capture : captured.captures) result.completedCaptures.push_back(capture.path);
            result.captureRuntimeError = captured.failure;
            if (result.captureRuntimeError.empty() && !captured.restore.restored) result.captureRuntimeError = captured.restore.reason;
            result.message = result.captureRuntimeError.empty() ? "D3D12 capture complete. Select a capture to open." : result.captureRuntimeError;
            return result;
        }, JobKind::Capture);
        return;
    }
    const auto tools = tools_; const auto serial = captureSerial_;
    const auto package = capturePackage_, arguments = captureArguments_, frames = captureFrames_;
    const auto executable = captureExecutable_, working = captureWorkingDirectory_, windowsArgs = windowsArguments_;
    const auto mode = captureMode_, api = captureApi_, length = captureLength_;
    const bool retainSources=glesRetainShaderSources_;
    Start("Capturing application", [this, tools, serial, package, arguments, frames, executable, working, windowsArgs, mode, api, length, session,retainSources,desktopGl] {
        if (mode == 0 && api == 1) {
            const auto target = ResolveReplayTarget(ReplayMode::Android, true, serial, tools.at("adb"), &cancel_);
            GlesCaptureOptions opts;
            opts.output = session; opts.package = package; opts.arguments = arguments;
            opts.retainShaderSources=retainSources;opts.serial = target.serial; opts.frames = static_cast<uint64_t>(std::max(1, length));
            opts.agent = std::filesystem::u8path(tools.at("gles_agent"));
            opts.validator = std::filesystem::u8path(tools.at("apitrace"));
            opts.enabled = true;
            opts.progress = [this](const std::string& phase) { SetCaptureProgress(phase); };
            const auto gles = CaptureAndroidGles({tools.at("adb"), target.serial, &cancel_}, opts);
            SetCaptureProgress("Opening and indexing the completed GLES trace");
            auto result = ImportCapture(gles.trace, session, tools, &cancel_);
            result.completedCaptures = {gles.trace};
            result.message = "GLES capture complete (" + std::to_string(gles.frames) + " frames, " + std::to_string(gles.calls) + " calls). " + result.message;
            return result;
        }
        CaptureResult captured;
        if (mode == 0) {
            const auto target = ResolveReplayTarget(ReplayMode::Android, true, serial, tools.at("adb"), &cancel_);
            CaptureRequest request; request.output = session; request.package = package; request.arguments = arguments; request.frames = frames;
            request.progress = [this](const std::string& phase) { SetCaptureProgress(phase); };
            captured = CaptureAndroid({tools.at("adb"), target.serial, &cancel_}, request);
        } else {
            ProcessRequest process; process.executable = executable; process.arguments = SplitProcessArguments(windowsArgs);
            if (desktopGl) {
                SetCaptureProgress("Recording OpenGL. Close the app to finish.");
                process.workingDirectory = working;
                process.timeout = std::chrono::seconds(600);
                captured = CaptureOpenGl(process, tools.at("apitrace"), session, &cancel_);
            } else {
                SetCaptureProgress("Launching application and recording frames");
                process.workingDirectory = working.empty() ? std::filesystem::u8path(executable).parent_path().u8string() : working;
                captured = CaptureWindows(process, tools.at("layer"), frames, session, &cancel_);
            }
        }
        SetCaptureProgress("Opening and indexing the completed capture");
        auto result = ImportCapture(captured.files.front(), session, tools, &cancel_);
        result.completedCaptures = captured.files;
        result.message = "Capture complete; " + std::to_string(captured.files.size()) + " file(s). " + result.message;
        return result;
    }, JobKind::Capture);
}
void Workspace::StartLiveCapture() {
    if (Busy() || HasUnsavedEdits()) { status_ = "Finish the current operation or export/revert shader edits first."; return; }
    if (CaptureSessionActive()) return;
    if (captureStyle_ == 0 && (captureLength_ < 1 || captureLength_ > 1000000)) { captureError_ = "Choose 1 to 1,000,000 frames per trigger."; return; }
    d3d12Capture_.reset();
    liveCapture_.reset(); glesSession_.reset(); captureSession_ = Session(sessionsDir_); captureError_.clear();
    completedCaptures_.clear();
    if (DesktopD3D12Capture()) {
        auto options = D3D12Options();
        Start("Arming D3D12 capture session", [options] {
            WorkspaceResult result;
            result.d3d12Session = std::make_shared<D3D12CaptureSession>(options);
            result.message = "D3D12 session is launching; no frames are recorded until triggered.";
            return result;
        }, JobKind::Capture);
        return;
    }
    if (captureMode_ == 0 && captureApi_ == 1) {
        const auto tools = tools_; const auto serial = captureSerial_;
        const auto package = capturePackage_, arguments = captureArguments_;
        const auto session = captureSession_;
        const auto fullHistory = glesFullHistory_;
        const bool retainSources=glesRetainShaderSources_;
        const bool liveDiagnostics=glesLiveEnabled_;
        const auto historyBytes = uint64_t(glesHistoryMiB_) * 1024 * 1024;
        const auto historyDuration = uint64_t(glesHistorySeconds_) * 1000;
        Start("Starting GLES capture session", [this, tools, serial, package, arguments, session, fullHistory, historyBytes, historyDuration,retainSources,liveDiagnostics] {
            const auto target = ResolveReplayTarget(ReplayMode::Android, true, serial, tools.at("adb"), &cancel_);
            GlesCaptureOptions opts;
            opts.output = session; opts.package = package; opts.arguments = arguments;
            opts.serial = target.serial; opts.enabled = true;
            opts.retainShaderSources=retainSources;opts.fullHistory = fullHistory; opts.historyMaxBytes = historyBytes; opts.historyDurationMs = historyDuration;
            opts.liveDiagnostics=liveDiagnostics;
            // Full coverage by default; the checkbox opts into the narrow "live" profile.
            if(liveDiagnostics&&glesLiveDraws_){opts.hookProfile="live";opts.hookDraws=false;}
            opts.agent = std::filesystem::u8path(tools.at("gles_agent"));
            opts.validator = std::filesystem::u8path(tools.at("apitrace"));
            opts.progress = [this](const std::string& phase) { SetCaptureProgress(phase); };
            WorkspaceResult r;
            r.glesSession = StartAndroidGles({tools.at("adb"), target.serial, &cancel_}, opts);
            r.message = "OpenGL ES session ready on " + target.serial + " (PID " + r.glesSession->pid + "). " +
                (fullHistory ? "Recording startup history within the configured limits. Play, then click Capture once." : "Browse-only mode. Play, then click Capture.");
            return r;
        }, JobKind::Capture);
        return;
    }
    LiveCaptureOptions options; options.android = captureMode_ == 0;
    options.capture.output = captureSession_; options.capture.package = capturePackage_; options.capture.arguments = captureArguments_;
    options.capture.progress = [this](const std::string& phase) { SetCaptureProgress(phase); };
    options.frames = captureStyle_ == 0 ? static_cast<uint32_t>(captureLength_) : 0;
    options.layerDirectory = tools_.at("layer"); options.infoTool = tools_.at("info");
    options.process.executable = captureExecutable_; options.process.arguments = SplitProcessArguments(windowsArguments_);
    options.process.workingDirectory = captureWorkingDirectory_;
    const auto tools = tools_; const auto serial = captureSerial_;
    Start("Arming capture session", [this, options, tools, serial] {
        WorkspaceResult result;
        if (options.android) {
            const auto target = ResolveReplayTarget(ReplayMode::Android, true, serial, tools.at("adb"), &cancel_);
            result.liveSession = std::make_shared<LiveCaptureSession>(options, AdbConnection{tools.at("adb"),target.serial});
        } else result.liveSession = std::make_shared<LiveCaptureSession>(options);
        result.message = "Capture session is launching. No frames are recorded until triggered."; return result;
    }, JobKind::Capture);
}
void Workspace::TriggerGlesCaptureGui() {
    if (Busy() || !glesSession_ || inspectionWorker_.Pending(GlesLiveLane::User)) return;
    PauseGlesInspectionReads();
    const auto session = *glesSession_;
    const auto tools = tools_;
    const auto frames = static_cast<uint64_t>(std::clamp(captureLength_, 1, 1000000));
    auto existing = completedCaptures_;
    Start("Triggering GLES capture (" + std::to_string(frames) + " frames)", [this, session, tools, frames, existing]() mutable {
        GlesTriggerOptions trig;
        trig.session = session.journal;
        trig.validator = std::filesystem::u8path(tools.at("apitrace"));
        trig.frames = frames;
        trig.progress = [this](const std::string& phase) { SetCaptureProgress(phase); };
        const auto captured = TriggerAndroidGles({tools.at("adb"), session.serial, &cancel_}, trig);
        existing.push_back(captured.trace);
        WorkspaceResult r;
        r.completedCaptures = std::move(existing);
        const auto replay = captured.manifestJson.value("replay", Json::object());
        r.message = "GLES capture complete: " + captured.trace.filename().u8string() + " (" +
            std::to_string(replay.value("window_frames", captured.frames)) + " captured frames, " +
            std::to_string(replay.value("warmup_frames", uint64_t{0})) + " startup frames, " + std::to_string(captured.calls) + " calls, " +
            std::to_string(captured.bytes) + " bytes).";
        return r;
    }, JobKind::Capture);
}
void Workspace::GlesLiveAction(const std::string& action, const std::vector<GlesLiveRule>& rules, const std::string& label) {
    if (Busy() || !glesSession_ || !glesSession_->liveDiagnostics || inspectionWorker_.Pending(GlesLiveLane::User)) return;
    PauseGlesInspectionReads();
    const auto session = *glesSession_;
    const auto tools = tools_;
    Start("GLES live diagnostics: " + action, [this, session, tools, action, rules, label] {
        GlesLiveDiagnosticsOptions options;
        options.session = session.journal;
        options.rules = rules;
        options.label = label;
        options.timeout = std::chrono::seconds(30);
        options.progress = [this](const std::string& phase) { SetCaptureProgress(phase); };
        const auto result = GlesLiveDiagnostics({tools.at("adb"), session.serial, &cancel_}, options, action);
        WorkspaceResult r;
        r.glesLiveStatus = result.status;
        r.glesLiveImage = result.screenshot;
        r.glesLiveRecord = result.record;
        const auto counters = result.status.value("counters", Json::object());
        if (action == "screenshot") {
            r.glesLiveMessage = "Saved a screenshot of the device to " + result.screenshot.u8string() + " with its record " +
                result.record.u8string() + ". This is a device screenshot of the running game, not a replayed frame.";
        } else if (action == "clear") {
            r.glesLiveMessage = "Rule set cleared: " + std::to_string(counters.value("replacements_deleted", uint64_t{0})) +
                " replacement program(s) deleted, " + std::to_string(counters.value("replacements_live", uint64_t{0})) + " active.";
        } else if (action == "apply") {
            r.glesLiveMessage = "View applied to " + std::to_string(counters.value("replacements_live", uint64_t{0})) + " program(s), " +
                std::to_string(counters.value("uniforms_translated", uint64_t{0})) + " uniform write(s) translated, " +
                std::to_string(counters.value("build_failures", uint64_t{0})) + " build failure(s).";
        } else {
            r.glesLiveMessage = std::to_string(counters.value("programs_seen", uint64_t{0})) + " program(s) seen, " +
                std::to_string(counters.value("binds_replacement", uint64_t{0})) + " bind(s) through replacements.";
        }
        r.message = r.glesLiveMessage;
        return r;
    }, JobKind::Capture);
}
void Workspace::EndGlesCaptureGui(bool closeGame) {
    if (Busy() || !glesSession_) return;
    if (inspection_ && !inspection_->borrowed) DetachGlesInspection();
    else PauseGlesInspectionReads();
    (void)closeGame; // StopAndroidGles restores owned state and stops the owned session process.
    const auto session = *glesSession_;
    const auto tools = tools_;
    Start("Stopping GLES capture session", [this, session, tools] {
        StopAndroidGles({tools.at("adb"), session.serial, &cancel_}, session.journal,
            [this](const std::string& phase) { SetCaptureProgress(phase); });
        WorkspaceResult r;
        r.glesSessionEnded = true;
        r.message = "OpenGL ES capture session ended and device state restored.";
        return r;
    }, JobKind::Capture);
}
void Workspace::PollLiveCapture() {
    if (d3d12Capture_) {
        if (d3d12Poll_.valid() && d3d12Poll_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            d3d12TriggerPending_ = false;
            try { d3d12State_ = d3d12Poll_.get(); }
            catch (const std::exception& error) {
                d3d12State_.phase = D3D12Phase::Failed;
                d3d12State_.detail = error.what();
            }
            if (d3d12State_.phase == D3D12Phase::Ended || d3d12State_.phase == D3D12Phase::Failed) {
                d3d12Ending_ = false;
                d3d12Action_ = D3D12Action::None;
            }
        }
        const auto state = D3D12LiveState();
        if (state.detail != liveCaptureDetail_) {
            liveCaptureDetail_ = state.detail;
            if (state.phase == LivePhase::Failed) {
                captureError_ = state.detail;
                captureSetupIssue_ = "runtime";
                captureResumeLaunch_ = false;
                ReportProblem("D3D12 capture failed", state.detail);
            }
            const auto indicator = state.phase == LivePhase::Failed ? PanelState::Failed :
                state.phase == LivePhase::Armed || state.phase == LivePhase::Ended ? PanelState::Inactive : PanelState::Running;
            panelStatuses_["Console"] = {indicator, state.detail};
        }
        const auto now = std::chrono::steady_clock::now();
        const bool terminal = d3d12State_.phase == D3D12Phase::Ended || d3d12State_.phase == D3D12Phase::Failed;
        if (!d3d12Poll_.valid() && (d3d12Action_ != D3D12Action::None || (!terminal && now >= d3d12NextPoll_))) {
            const auto action = d3d12Action_;
            d3d12Action_ = D3D12Action::None;
            d3d12TriggerPending_ = action == D3D12Action::Capture;
            d3d12NextPoll_ = now + std::chrono::milliseconds(40);
            d3d12Poll_ = std::async(std::launch::async, [session = d3d12Capture_, action] {
                if (action == D3D12Action::End) {
                    const auto restore = session->End(true);
                    auto result = session->State();
                    if (!restore.restored) result.pendingRestoration = restore.reason;
                    return result;
                }
                if (action == D3D12Action::Capture) session->Capture();
                if (action == D3D12Action::Stop) session->StopCapture();
                session->Poll();
                return session->State();
            });
        }
        return;
    }
    if(!liveCapture_)return;const auto state=liveCapture_->State();
    const bool running=state.phase==LivePhase::Starting||state.phase==LivePhase::Triggering||state.phase==LivePhase::Recording||state.phase==LivePhase::Stopping||state.phase==LivePhase::Retrieving;
    if(state.detail!=liveCaptureDetail_){
        liveCaptureDetail_=state.detail;
        if(state.phase==LivePhase::Failed){captureError_=state.detail;captureSetupIssue_="runtime";captureResumeLaunch_=false;ReportProblem("Capture failed",state.detail);}
        const auto indicator=state.phase==LivePhase::Failed?PanelState::Failed:running?PanelState::Running:state.phase==LivePhase::Armed&&!state.captures.empty()?PanelState::Success:PanelState::Inactive;
        panelStatuses_["Console"]={indicator,state.detail};
    }
    if(running||Busy())panelStatuses_["Console"]={PanelState::Running,running?state.detail:jobName_};
}
} // namespace gfx
