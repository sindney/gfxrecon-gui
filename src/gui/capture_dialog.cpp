#include "gui/workspace.h"
#include "platform/dialogs.h"
#include "core/log.h"
#include <misc/cpp/imgui_stdlib.h>
#include <algorithm>

namespace gfx {
namespace {
void Tip(const char* text){
    if(ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip|ImGuiHoveredFlags_AllowWhenDisabled))ImGui::SetTooltip("%s",text);
}
bool Active(const std::optional<LiveCaptureState>& state){return state&&state->phase!=LivePhase::Ended&&state->phase!=LivePhase::Failed;}
const char* PhaseName(LivePhase phase){
    switch(phase){
    case LivePhase::Starting:return "Launching...";
    case LivePhase::Armed:return "Ready";
    case LivePhase::Triggering:return "Starting capture...";
    case LivePhase::Recording:return "Recording";
    case LivePhase::Stopping:return "Finishing...";
    case LivePhase::Retrieving:return "Retrieving...";
    case LivePhase::Ended:return "Session ended";
    case LivePhase::Failed:return "Capture failed";
    }return "";
}
}
void Workspace::SetCaptureProgress(const std::string& phase){
    std::lock_guard<std::mutex> lock(capturePhaseMutex_);
    if(capturePhase_!=phase){capturePhase_=phase;LOGI("capture")<<phase;}
}
void Workspace::DrawCaptureDevice(){
    SelectCaptureDevice();
#ifdef __APPLE__
    const char* local = "Local macOS";
#else
    const char* local = "Local Windows";
#endif
    std::string preview=captureMode_==1?local:captureSerial_.empty()?"No device":captureSerial_;
    if(captureMode_==0&&deviceInfo_&&deviceInfo_->serial==captureSerial_)preview=deviceInfo_->model+" ("+captureSerial_+")";
    ImGui::BeginDisabled(Busy()||CaptureTargetLocked());
    ImGui::SetNextItemWidth(std::max(140.0f,ImGui::GetContentRegionAvail().x-ImGui::CalcTextSize("Refresh").x-ImGui::GetFrameHeight()-ImGui::GetStyle().ItemSpacing.x));
    if(ImGui::BeginCombo("##capture-device",preview.c_str())){
        for(const auto& device:devices_){
            ImGui::BeginDisabled(device.state!="device");
            const auto label=device.serial+(device.state=="device"?std::string{}:" ("+device.state+")");
            if(ImGui::Selectable(label.c_str(),captureMode_==0&&captureSerial_==device.serial)){
                captureMode_=0;captureSerial_=device.serial;deviceInfo_.reset();captureSetupReady_=false;captureError_.clear();captureInspectPending_=true;
            }
            ImGui::EndDisabled();Tip(device.details.c_str());
        }
#if defined(__APPLE__) || defined(_WIN32)
        if(!devices_.empty())ImGui::Separator();
        if(ImGui::Selectable(local,captureMode_==1)){captureMode_=1;captureSetupReady_=false;captureInspectPending_=captureDiscoverPending_=false;captureError_.clear();}
#endif
        ImGui::EndCombo();
    }
    Tip("Capture target. A new idle capture selects the first ready connected phone.\nTarget selection is locked while its capture session or launched app is running.");
    ImGui::SameLine();ImGui::BeginDisabled(!ToolAvailable("adb"));
    if(ImGui::Button("Refresh")){captureDiscoverPending_=false;RefreshDevices();}
    ImGui::EndDisabled();Tip("Refresh connected Android devices. Configure adb in Settings if unavailable.");
    ImGui::EndDisabled();
}
void Workspace::DrawCaptureSetup(){
    if(captureRepairOpen_){ImGui::OpenPopup("Capture setup");captureRepairOpen_=false;}
    if(!ImGui::IsPopupOpen("Capture setup"))return;
    const float width=std::min(ImGui::GetFontSize()*30,ImGui::GetMainViewport()->WorkSize.x*.9f);
    ImGui::SetNextWindowSize(ImVec2(width,0),ImGuiCond_Appearing);
    bool open=true;
    if(ImGui::BeginPopupModal("Capture setup",&open,ImGuiWindowFlags_AlwaysAutoResize|ImGuiWindowFlags_NoDocking)){
        const char* summary=captureSetupIssue_=="replay-apk"?"Install capture support on this device.":
            captureSetupIssue_=="tools"?"Capture tools need attention.":captureSetupIssue_=="device"?"Check the selected phone's connection and unlock state.":
            captureSetupIssue_=="target"?"Check that the app is installed and debuggable.":captureSetupIssue_=="options"?"Check recording options.":"Capture could not continue.";
        if(captureSetupIssue_=="tools"||captureSetupIssue_=="options")summary=captureError_.c_str();
        ImGui::TextWrapped("%s",summary);Tip(captureError_.c_str());
        if(ImGui::CollapsingHeader("Details"))ImGui::TextWrapped("%s",captureError_.c_str());
        if(captureSetupIssue_=="replay-apk"){
            ImGui::BeginDisabled(Busy()||captureSerial_.empty()||!ToolAvailable("replay_apk"));
            if(ImGui::Button("Install replay APK"))InstallReplayApk();
            ImGui::EndDisabled();Tip("Install the compatible replay/layer APK on the selected phone. Android 11+ package visibility is configured automatically. Then Retry.");
        }
        ImGui::BeginDisabled(Busy());
        if(ImGui::Button("Retry")){CheckCaptureSetup(captureResumeLaunch_);ImGui::CloseCurrentPopup();}
        ImGui::EndDisabled();Tip("Check the environment again and continue the requested launch when ready.");
        ImGui::SameLine();
        if(ImGui::Button("Settings...")){captureLaunchPending_=captureResumeLaunch_=false;captureFocusTools_=captureSetupIssue_=="tools";captureOpenTools_=true;ImGui::CloseCurrentPopup();}
        Tip("Open Settings > Tools and devices for capture environment and tool configuration.");
        ImGui::SameLine();if(ImGui::Button("Cancel")){captureLaunchPending_=captureResumeLaunch_=false;ImGui::CloseCurrentPopup();}
        ImGui::EndPopup();
    }
    if(!open)captureLaunchPending_=captureResumeLaunch_=false;
}
void Workspace::DrawCaptureEnvironment(){
    if(!captureSettingsVisited_){captureSettingsVisited_=true;if(devices_.empty()&&ToolAvailable("adb"))captureDiscoverPending_=true;}
    if(ImGui::CollapsingHeader("Capture environment",ImGuiTreeNodeFlags_DefaultOpen)){
        PollCaptureSetup();DrawCaptureDevice();
        ImGui::BeginDisabled(Busy()||CaptureTargetLocked());
        if(ImGui::Button("Probe"))CheckCaptureSetup();Tip("Check capture support on the selected target.");
        ImGui::SameLine();ImGui::BeginDisabled(captureMode_!=0||captureSerial_.empty()||!ToolAvailable("replay_apk"));
        if(ImGui::Button("Install replay APK"))InstallReplayApk();
        ImGui::EndDisabled();Tip("Install the capture layer and replay backend on the selected phone, including Android 11+ package visibility.");
        ImGui::SameLine();ImGui::BeginDisabled(captureMode_!=0||captureSerial_.empty()||!ToolAvailable("test_apk"));
        if(ImGui::Button("Install test sample"))InstallReplayApk(true);
        ImGui::EndDisabled();Tip("Optional Vulkan sample app for testing capture; not needed for your own app.");
        ImGui::EndDisabled();
        if(deviceInfo_)ImGui::TextDisabled("%s | Android %s",deviceInfo_->model.c_str(),deviceInfo_->androidVersion.c_str());
        else ImGui::TextUnformatted(" "); // Keep tool fields stationary when an asynchronous probe fills this row.
        DrawCaptureSetup();
        if(captureOpenTools_){captureOpenTools_=false;captureFocusTools_=true;}
    }
}
void Workspace::DrawCapture(){
    if(showCapture_){ImGui::OpenPopup("Capture application");showCapture_=false;}
    if(!ImGui::IsPopupOpen("Capture application"))return;
    const float width=std::min(ImGui::GetFontSize()*34,ImGui::GetMainViewport()->WorkSize.x*.94f);
    ImGui::SetNextWindowSize(ImVec2(width,0),ImGuiCond_Appearing);
    ImGui::SetNextWindowSizeConstraints(ImVec2(width,0),ImVec2(width,ImGui::GetMainViewport()->WorkSize.y*.9f));
    bool open=true;
    if(!ImGui::BeginPopupModal("Capture application",&open,ImGuiWindowFlags_NoDocking|ImGuiWindowFlags_NoSavedSettings|ImGuiWindowFlags_AlwaysAutoResize)){
        if(!open){captureLaunchPending_=captureResumeLaunch_=false;captureDiscoverPending_=captureInspectPending_=false;}
        return;
    }
    PollCaptureSetup();
    const float fieldX=ImGui::GetCursorPosX()+ImGui::CalcTextSize(captureMode_==1?"Executable":"Arguments").x+ImGui::GetStyle().ItemSpacing.x;
    ImGui::TextUnformatted("Device");ImGui::SameLine(fieldX);DrawCaptureDevice();
    ImGui::BeginDisabled(Busy()||CaptureTargetLocked());
    if(captureMode_==0){
        ImGui::TextUnformatted("API");ImGui::SameLine(fieldX);
        ImGui::SetNextItemWidth(ImGui::GetFontSize()*14);
        if(ImGui::Combo("##capture-api",&captureApi_,"Vulkan (GFXReconstruct)\0OpenGL ES (apitrace)\0")){
            captureSetupReady_=false;captureError_.clear();
            if(captureApi_==1&&captureStyle_==1)captureStyle_=0;
        }
        Tip("Graphics API backend. Vulkan uses the GFXReconstruct layer; OpenGL ES uses the native JDWP/apitrace agent.");
        ImGui::TextUnformatted("App");ImGui::SameLine(fieldX);
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x-ImGui::GetFrameHeight()-ImGui::GetStyle().ItemSpacing.x);
        if(ImGui::InputTextWithHint("##capture-package","com.example.game",&capturePackage_)){captureSetupReady_=false;captureArguments_.clear();captureError_.clear();}
        Tip("Android package to launch. Use a debuggable app running Vulkan or OpenGL ES. Launch restarts it once; later captures keep it running.");
        ImGui::SameLine();ImGui::BeginDisabled(!deviceInfo_);
        if(ImGui::BeginCombo("##capture-apps",nullptr,ImGuiComboFlags_NoPreview)){
            for(const auto& package:deviceInfo_->packages)if(ImGui::Selectable(package.c_str(),capturePackage_==package)){capturePackage_=package;captureArguments_.clear();captureSetupReady_=false;captureError_.clear();}
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();Tip("Installed apps on the selected phone. Probe or Refresh to update the list.");
    }else{
        ImGui::TextUnformatted("API");ImGui::SameLine(fieldX);
#ifdef _WIN32
        ImGui::SetNextItemWidth(ImGui::GetFontSize()*19);
        if(ImGui::Combo("##desktop-capture-api", &captureDesktopApi_, "Vulkan (GFXReconstruct)\0OpenGL (apitrace)\0Direct3D 12 (GFXReconstruct)\0")){
            captureSetupReady_=false;captureError_.clear();
        }
#else
        ImGui::TextUnformatted("OpenGL (apitrace)");
#endif
        ImGui::TextUnformatted("Executable");ImGui::SameLine(fieldX);
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x-ImGui::CalcTextSize("Browse...").x-ImGui::GetStyle().FramePadding.x*2-ImGui::GetStyle().ItemSpacing.x);
        ImGui::InputText("##capture-executable",&captureExecutable_);ImGui::SameLine();
        if(ImGui::Button("Browse...")){
#ifdef __APPLE__
            const auto path=tpl::OpenFileDialog("OpenGL application","*");
#else
            const auto path=tpl::OpenFileDialog("Executable","exe");
#endif
            if(path)captureExecutable_=*path;
        }
    }
    const bool desktopGl = DesktopOpenGlCapture();
    ImGui::TextUnformatted("Timing");ImGui::SameLine(fieldX);
    ImGui::SetNextItemWidth(ImGui::GetFontSize()*10);
    if(desktopGl) ImGui::TextUnformatted("From launch until app exits");
    else if(captureMode_==0&&captureApi_==1){
        int glesTiming=captureStyle_==2?1:0;
        if(ImGui::Combo("##capture-timing",&glesTiming,"N frames (on-demand)\0Scheduled (launch)\0"))captureStyle_=glesTiming==1?2:0;
    }else ImGui::Combo("##capture-timing",&captureStyle_,"N frames\0Manual\0Scheduled\0");
    if(!desktopGl)Tip("N frames: repeated bursts after launch. Manual: record until End session (Vulkan). Scheduled: record at launch and close the app afterward.");
    ImGui::EndDisabled();
    ImGui::BeginDisabled(Busy()||(CaptureTargetLocked()&&!glesSession_));
    if(!desktopGl&&(captureStyle_==0||(captureMode_==0&&captureApi_==1&&captureStyle_==2))){ImGui::SameLine();ImGui::TextUnformatted("Frames");ImGui::SameLine();ImGui::SetNextItemWidth(ImGui::GetFontSize()*5);ImGui::InputInt("##capture-frames",&captureLength_);Tip("Frames per capture.");}
    ImGui::EndDisabled();
    if (captureMode_ == 0 && captureApi_ == 1) {
        if (ImGui::CollapsingHeader("Advanced capture options")) {
            ImGui::BeginDisabled(Busy() || CaptureTargetLocked());
            ImGui::Checkbox("Retain GLSL shader sources", &glesRetainShaderSources_);
            Tip("Asks compatible apps to submit GLSL by advertising program-binary caching as unavailable before startup. This can increase shader compilation time.");
            if (captureStyle_ != 2) {
                ImGui::Checkbox("Live shader diagnostics", &glesLiveEnabled_);
                Tip("Adds a panel for listing the programs the game has bound and replacing selected ones with built-in diagnostic views while the game runs. The session keeps the capture path's full hook coverage, so per-program draw counts are available.");
                ImGui::BeginDisabled(!glesLiveEnabled_);
                ImGui::Checkbox("Use the narrow hook profile (no draw counts)", &glesLiveDraws_);
                Tip("Registers only glGet*, glUseProgram and glUniform*. Replacement still works, but per-program draw counts are reported as unavailable.");
                ImGui::EndDisabled();
                ImGui::Checkbox("Replayable capture (full startup history)", &glesFullHistory_);
                Tip("Records startup and gameplay for replay. This increases recording overhead and can create large trace files.");
                ImGui::BeginDisabled(!glesFullHistory_);
                ImGui::SetNextItemWidth(ImGui::GetFontSize() * 7);
                ImGui::InputInt("Trace disk limit (MiB)", &glesHistoryMiB_);
                Tip("Compressed trace size on the device. Android replay has a 4 GiB input budget shared by the trace and runner.");
                ImGui::SetNextItemWidth(ImGui::GetFontSize() * 7);
                ImGui::InputInt("Time from launch (seconds)", &glesHistorySeconds_);
                Tip("Elapsed recording time from launch, including time spent reaching the scene.");
                glesHistoryMiB_ = std::clamp(glesHistoryMiB_, 64, 4096);
                glesHistorySeconds_ = std::clamp(glesHistorySeconds_, 10, 1800);
                ImGui::EndDisabled();
            }
            ImGui::EndDisabled();
        }
        if (captureStyle_ != 2)
            ImGui::TextWrapped("%s", glesFullHistory_
                ? "Replayable capture records startup history. Capture once per launch."
                : "Browse-only mode records repeatable windows for call inspection.");
    }
    ImGui::BeginDisabled(Busy()||CaptureTargetLocked());
    if(!desktopGl&&captureStyle_==2&&!(captureMode_==0&&captureApi_==1)){ImGui::SameLine();ImGui::SetNextItemWidth(ImGui::GetFontSize()*7);ImGui::InputText("Frame range",&captureFrames_);Tip("Ascending 1-based frame ranges, such as 1-3 or 10,20-25.");}
    ImGui::TextUnformatted("Arguments");ImGui::SameLine(fieldX);ImGui::SetNextItemWidth(-1);
    ImGui::InputText("##capture-arguments",captureMode_==0?&captureArguments_:&windowsArguments_);Tip("Optional launch arguments. Leave empty for the app's defaults.");
    if(captureMode_==1){ImGui::TextUnformatted("Directory");ImGui::SameLine(fieldX);ImGui::SetNextItemWidth(-1);ImGui::InputText("##capture-directory",&captureWorkingDirectory_);Tip("Working directory for the launched executable.");}
    ImGui::EndDisabled();
    ImGui::Separator();DrawLiveCapture();
    DrawCaptureSetup();
    if(captureOpenTools_){captureOpenTools_=false;RequestTools();ImGui::CloseCurrentPopup();}
    if(!open){captureLaunchPending_=captureResumeLaunch_=false;captureDiscoverPending_=captureInspectPending_=false;}
    ImGui::EndPopup();
}
void Workspace::DrawGlesLivePanel(){
    if(!glesSession_||!glesSession_->liveDiagnostics)return;
    if(!ImGui::CollapsingHeader("Live shader diagnostics"))return;
    ImGui::TextWrapped("Replace selected programs in the running game with a built-in view, then save a screenshot of the device. The screenshot shows the device screen, not a replayed frame.");
    auto views=GlesLiveViews();
    views.erase(std::remove(views.begin(),views.end(),"program_id"),views.end()); // this view needs a CLI rule-file palette slot
    const auto label=[](const std::string& view){return view=="uv_density"?"UV checkerboard":view.c_str();};
    ImGui::BeginDisabled(Busy() || inspectionWorker_.Pending(GlesLiveLane::User));
    if(ImGui::Button("Refresh programs"))GlesLiveAction("list");
    ImGui::SameLine();
    if(ImGui::Button("Clear view"))GlesLiveAction("clear");
    ImGui::SameLine();
    if(ImGui::Button("Save screenshot"))GlesLiveAction("screenshot",{},"view");
    ImGui::EndDisabled();
    ImGui::TextUnformatted("View");ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetFontSize()*12);
    if(ImGui::BeginCombo("##gles-live-view",label(views[size_t(std::clamp(glesLiveView_,0,int(views.size())-1))]))){
        for(int index=0;index<int(views.size());++index)
            if(ImGui::Selectable(label(views[size_t(index)]),glesLiveView_==index)){glesLiveView_=index;try{SaveConfiguration();}catch(const std::exception& error){LOGE("settings")<<error.what();}}
        ImGui::EndCombo();
    }
    ImGui::SetNextItemWidth(-1);
    if(ImGui::InputTextWithHint("Match text","fragment source contains (leave empty to use the selection)",&glesLiveMatch_)){
        try{SaveConfiguration();}catch(const std::exception& error){LOGE("settings")<<error.what();}
    }
    const auto& status=glesLiveStatus_;
    const auto programs=status.value("programs",Json::array());
    const bool counts=status.value("draw_counts_available",false);
    if(ImGui::BeginTable("gles-live-programs",5,ImGuiTableFlags_Borders|ImGuiTableFlags_RowBg|ImGuiTableFlags_ScrollY,ImVec2(0,ImGui::GetFrameHeightWithSpacing()*6))){
        ImGui::TableSetupScrollFreeze(0,1);
        ImGui::TableSetupColumn("Sel",ImGuiTableColumnFlags_WidthFixed,ImGui::GetFontSize()*2.2f);
        ImGui::TableSetupColumn("Program",ImGuiTableColumnFlags_WidthFixed,ImGui::GetFontSize()*8);
        ImGui::TableSetupColumn(counts?"Draws":"Binds",ImGuiTableColumnFlags_WidthFixed,ImGui::GetFontSize()*5);
        ImGui::TableSetupColumn("State",ImGuiTableColumnFlags_WidthFixed,ImGui::GetFontSize()*7);
        ImGui::TableSetupColumn("Fragment source",ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();
        for(const auto& program:programs){
            const auto identity=program.value("identity",std::string{});
            if(identity.empty())continue;
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            const bool selectable = program.value("fragment_bytes", 0u) > 0;
            bool selected=glesLiveSelection_.count(identity)!=0;
            ImGui::BeginDisabled(!selectable);
            if(ImGui::Checkbox(("##sel-"+identity).c_str(),&selected)){
                if(selected)glesLiveSelection_.insert(identity);else glesLiveSelection_.erase(identity);
            }
            ImGui::EndDisabled();
            ImGui::TableSetColumnIndex(1);
            ImGui::Text("%u",program.value("program",0u));
            Tip(identity.c_str());
            ImGui::TableSetColumnIndex(2);
            if(counts)ImGui::Text("%llu",static_cast<unsigned long long>(program.value("draws",uint64_t{0})));
            else ImGui::TextDisabled("n/a");
            ImGui::TableSetColumnIndex(3);
            const auto state=program.value("state",std::string{"original"});
            if(state=="replaced")ImGui::TextColored(ImVec4(0.4f,0.9f,0.4f,1),"%s",program.value("view","view").c_str());
            else if(state=="failed")ImGui::TextColored(ImVec4(1,0.4f,0.4f,1),"failed");
            else ImGui::TextDisabled("%s",state.c_str());
            ImGui::TableSetColumnIndex(4);
            const auto preview=program.value("preview",Json());
            if(preview.is_string()){
                std::string line=preview.get<std::string>();
                const auto newline=line.find('\n');
                if(newline!=std::string::npos)line.resize(newline);
                ImGui::TextUnformatted(line.c_str());
                Tip(preview.get<std::string>().c_str());
            }else ImGui::TextDisabled("%s",program.value("preview_reason","no preview").c_str());
        }
        ImGui::EndTable();
    }
    if(!counts)ImGui::TextDisabled("Draw counts are unavailable: the session's hook profile does not intercept draw calls.");
    const auto counters=status.value("counters",Json::object());
    if(!counters.empty()){
        ImGui::Text("Programs seen %llu | replacement binds %llu | active replacements %llu | deleted %llu | uniform writes translated %llu | failures %llu",
            static_cast<unsigned long long>(counters.value("programs_seen",uint64_t{0})),
            static_cast<unsigned long long>(counters.value("binds_replacement",uint64_t{0})),
            static_cast<unsigned long long>(counters.value("replacements_live",uint64_t{0})),
            static_cast<unsigned long long>(counters.value("replacements_deleted",uint64_t{0})),
            static_cast<unsigned long long>(counters.value("uniforms_translated",uint64_t{0})),
            static_cast<unsigned long long>(counters.value("build_failures",uint64_t{0})));
    }
    for(const auto& failure:status.value("failures",Json::array()))
        ImGui::TextColored(ImVec4(1,0.4f,0.4f,1),"%s: %s",failure.value("identity","program").c_str(),failure.value("message","").c_str());
    if(!glesLiveMessage_.empty())ImGui::TextWrapped("%s",glesLiveMessage_.c_str());
    if(!glesLiveImage_.empty())ImGui::TextDisabled("Screenshot: %s",glesLiveImage_.u8string().c_str());
    ImGui::BeginDisabled(Busy() || inspectionWorker_.Pending(GlesLiveLane::User) || (glesLiveMatch_.empty()&&glesLiveSelection_.empty()));
    if(ImGui::Button("Apply view")){
        std::vector<GlesLiveRule> rules;
        const auto view=views[size_t(std::clamp(glesLiveView_,0,int(views.size())-1))];
        if(!glesLiveMatch_.empty()){GlesLiveRule rule;rule.view=view;rule.match=glesLiveMatch_;rules.push_back(rule);}
        for(const auto& identity:glesLiveSelection_){GlesLiveRule rule;rule.view=view;rule.identity=identity;rules.push_back(rule);}
        GlesLiveAction("apply",rules);
    }
    ImGui::EndDisabled();
    Tip("Applies the chosen view to the programs selected in the list and to every program whose fragment source contains the match text.");
}
void Workspace::DrawLiveCapture(){
    const auto state=LiveState();const bool active=Active(state);
    const bool desktopGl=DesktopOpenGlCapture();
    const bool pending=state&&state->commandPending;
    const bool hasTarget=captureMode_==0?!captureSerial_.empty()&&!capturePackage_.empty():!captureExecutable_.empty();
    const bool lengthValid=desktopGl||captureStyle_!=0||(captureLength_>=1&&captureLength_<=1000000);
    ImGui::BeginDisabled(Busy()||active||pending||captureInProgress_||!hasTarget||!lengthValid||HasUnsavedEdits());
    if(ImGui::Button("Launch"))CheckCaptureSetup(true);
    ImGui::EndDisabled();
    const bool recordsGlesHistory = captureMode_ == 0 && captureApi_ == 1 && captureStyle_ != 2 && glesFullHistory_;
    Tip(desktopGl ? "Launch through apitrace. Close the app to finish the recording." :
        recordsGlesHistory ? "Check setup and launch the app. Startup history starts recording immediately. Use Capture after reaching the scene."
                          : "Check setup and launch with tracking armed. Recording starts at Capture or at launch in Scheduled mode.");
    if(desktopGl || (DesktopD3D12Capture() && captureStyle_ == 2)){
        if(captureInProgress_){ImGui::SameLine();if(ImGui::Button("Cancel capture"))CancelJob();}
    }else{
    ImGui::SameLine();ImGui::BeginDisabled(Busy()||pending||!state||state->phase!=LivePhase::Armed||
        (glesSession_&&(glesHistoryConsumed_||inspectionWorker_.Pending(GlesLiveLane::User))));
    if(ImGui::Button("Capture")){
        if(glesSession_) TriggerGlesCaptureGui();
        else if(d3d12Capture_) d3d12Action_ = D3D12Action::Capture;
        else if(liveCapture_) liveCapture_->Capture();
    }
    ImGui::EndDisabled();Tip("Record the chosen frame count, or start manual recording. Available once the app is armed; it becomes available again after retrieval.");
    if (d3d12Capture_ && captureStyle_ == 1 && state && state->phase == LivePhase::Recording) {
        ImGui::SameLine();
        ImGui::BeginDisabled(pending);
        if (ImGui::Button("Stop recording")) StopCaptureRecording();
        ImGui::EndDisabled();
    }
    if(glesSession_&&glesHistoryConsumed_)ImGui::TextWrapped("Replayable capture saved. End this session and launch again for the next capture.");
    ImGui::SameLine();ImGui::BeginDisabled((d3d12Capture_&&Busy())||(state&&state->endingSession)||(!active&&(!state||!state->gameRunning)));
    if(ImGui::Button("End session"))ImGui::OpenPopup("End session");
    ImGui::EndDisabled();Tip("Finish any recording, end capture monitoring and restore settings. Choose whether to close the app or leave it running.");
    }
    ImGui::SameLine();ImGui::BeginDisabled(Busy()||CaptureTargetLocked());
    if(ImGui::Button("Probe"))CheckCaptureSetup();
    ImGui::EndDisabled();Tip("Optional environment check. Launch always checks the current settings automatically.");
    ImGui::SameLine();if(ImGui::Button("Settings")){captureLaunchPending_=captureResumeLaunch_=false;captureRepairOpen_=false;captureOpenTools_=true;}
    Tip("Capture support, APK installation and tool paths in Settings > Tools and devices.");
    std::string detail;
    if(captureInProgress_){std::lock_guard<std::mutex> lock(capturePhaseMutex_);detail=capturePhase_;ImGui::TextDisabled("%s",desktopGl?detail.c_str():"Scheduled capture...");}
    else if(Busy()&&(captureLaunchPending_||jobName_=="Checking capture setup"||jobName_=="Discovering Android devices")){
        detail=jobName_;ImGui::TextDisabled("%s",jobName_=="Discovering Android devices"?"Finding devices...":"Checking setup...");
    }
    else if(state){detail=state->detail;ImGui::TextDisabled("%s",state->endingSession?"Ending session...":state->commandPending?"Requesting capture...":PhaseName(state->phase));}
    else{detail=captureError_;ImGui::TextDisabled("%s",!captureError_.empty()?"Needs setup":!hasTarget?(desktopGl?"Choose an executable":"Select an app and device"):captureSetupReady_?"Ready to launch":"Launch to begin");}
    Tip(detail.c_str());
    if(!captureError_.empty()&&!active){ImGui::SameLine();if(ImGui::SmallButton("Setup..."))captureRepairOpen_=true;}
    if (glesSession_ && glesSession_->liveDiagnostics) {
        ImGui::BeginDisabled(Busy());
        if (ImGui::Button("Live Inspection")) {
            OpenGlesInspection(glesSession_->journal, false);
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
    }
    DrawGlesLivePanel();
    const auto& captures=state&&!state->captures.empty()?state->captures:completedCaptures_;
    if(!captures.empty()){
        ImGui::Separator();
        if(ImGui::BeginChild("capture-results",ImVec2(0,std::min<float>(captures.size(),4)*ImGui::GetFrameHeightWithSpacing()+8),ImGuiChildFlags_None))
            for(const auto& file:captures)DrawCompletedCapture(file);
        ImGui::EndChild();
    }
    if(ImGui::IsPopupOpen("End session")){
        ImGui::SetNextWindowSize(ImVec2(std::min(ImGui::GetFontSize()*28,ImGui::GetMainViewport()->WorkSize.x*.9f),0),ImGuiCond_Appearing);
        bool open=true;
        if(ImGui::BeginPopupModal("End session",&open,ImGuiWindowFlags_AlwaysAutoResize|ImGuiWindowFlags_NoDocking)){
            if (d3d12Capture_) {
                ImGui::TextWrapped("Close the app to release its capture libraries and restore its directory.");
                ImGui::BeginDisabled(Busy());
                if (ImGui::Button("End session and close app")) { EndCaptureSession(true); ImGui::CloseCurrentPopup(); }
                ImGui::EndDisabled(); ImGui::SameLine();
                if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
            } else if (glesSession_) {
                ImGui::TextWrapped("Ending a GLES session closes the app to release the injected agent and its files.");
                ImGui::BeginDisabled(Busy());
                if (ImGui::Button("End session and close app")) { EndGlesCaptureGui(true); ImGui::CloseCurrentPopup(); }
                ImGui::EndDisabled(); ImGui::SameLine();
                if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
            } else {
                ImGui::TextWrapped("Close the app when ending this session?");
                if(ImGui::Button("Yes",ImVec2(ImGui::GetFontSize()*4,0))){if(liveCapture_)liveCapture_->End(true);ImGui::CloseCurrentPopup();}
                Tip("End the session and close its launched app.");
                ImGui::SameLine();
                if(ImGui::Button("No",ImVec2(ImGui::GetFontSize()*4,0))){if(liveCapture_)liveCapture_->End(false);ImGui::CloseCurrentPopup();}
                Tip("End the session and keep its app running.");ImGui::SetItemDefaultFocus();
            }
            ImGui::EndPopup();
        }
    }
}
} // namespace gfx
