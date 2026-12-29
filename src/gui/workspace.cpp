#include "gui/workspace.h"
#include "gui/inspection_widgets.h"
#include "shaders/diagnostics.h"

#include "core/log.h"
#include "core/settings.h"
#include "core/artifacts.h"
#include "analysis/cache.h"
#include "analysis/import.h"
#include "replay/gles_replay.h"
#include "analysis/image_details.h"
#include "analysis/image_subresources.h"
#include "core/image_io.h"
#include "core/tools.h"
#include "shaders/decode.h"
#include "platform/device_lock.h"
#include "platform/process.h"
#include "shaders/syntax.h"
#include "shaders/interface.h"
#include "shaders/metadata.h"
#include "gui/fonts.h"
#include "gui/refresh_overlay.h"
#include "platform/dialogs.h"
#include <misc/cpp/imgui_stdlib.h>
#include <fstream>
#include <sstream>
#include <cstring>
#include <cstdlib>

namespace gfx {
namespace {
bool CaptureSetupJob(const std::string& name){return name=="Checking capture setup"||name=="Discovering Android devices";}
std::string ReadText(const std::filesystem::path& file) {
    std::ifstream input(file, std::ios::binary);
    if (!input) throw std::runtime_error("Cannot read " + file.u8string());
    return {std::istreambuf_iterator<char>(input), {}};
}
void WriteText(const std::filesystem::path& file, const std::string& text) {
    std::ofstream out(file, std::ios::binary);
    if (!(out << text)) throw std::runtime_error("Cannot write " + file.u8string());
}
std::filesystem::path NewSession(const std::filesystem::path& root) {
    const auto stamp = std::chrono::system_clock::now().time_since_epoch().count();
    auto path = root / std::to_string(stamp);
    if (!std::filesystem::create_directories(path)) throw std::runtime_error("Could not create a unique session directory");
    return path;
}
std::string ShaderKey(const ShaderStage& stage){return std::to_string(stage.module)+"|"+stage.stage+"|"+stage.entry+"|"+stage.specialization.dump();}
WorkspaceResult LoadShaderDocument(const std::filesystem::path& path, const ShaderStage& stage,
                             const std::map<std::string, std::string>& tools, const std::atomic_bool* cancel) {
    const auto decoded = gfx::DecodeShader(path, stage, tools, cancel);
    WorkspaceResult r;
    r.shader = true;
    r.shaderInfo = decoded.stage;
    r.shaderPath = path.u8string();
    r.capturedSource = decoded.capturedSource;
    r.shaderMetadata = decoded.metadata.dump(2);
    r.reflection = decoded.reflection;
    r.text = decoded.glsl;
    r.assembly = decoded.assembly;
    r.message = "Shader loaded. GLSL is reconstructed. " + std::string(r.capturedSource.empty() ?
        "No embedded source was recorded; debug metadata remains inspectable." : "Embedded source is available under Captured source.");
    return r;
}
} // namespace
WorkspaceResult Workspace::ImportCapture(const std::filesystem::path& file, const std::filesystem::path& session,
                               const std::map<std::string, std::string>& tools, const std::atomic_bool* cancel) {
    const auto imported = gfx::ImportCapture(file, session.parent_path() / "cache", tools, cancel);
    WorkspaceResult result;
    result.session = imported.directory; result.capture = imported.capture; result.message = imported.message;
    return result;
}
void Workspace::Init(const std::filesystem::path& dir) {
    settingsDir_ = dir;
    sessionsDir_ = dir / "sessions";
    tools_ = ResolveTools(dir, std::filesystem::u8path(tpl::ExeDirectory()));
    ConfigureDeviceLocks(dir / "locks");
    RefreshToolAvailability();
    const auto preferences = dir / "gfxrecon_preferences.json";
    if (std::filesystem::is_regular_file(preferences)) {
        try {
            const auto saved = Json::parse(ReadText(preferences));
            const int mode = saved.value("replay_mode", 0);
            validationReplay_=saved.value("validation_replay",false);phoneScreenOff_=saved.value("phone_screen_off",false);
            optimizeReplay_ = saved.value("optimize_replay", true);
            fullDrawReplay_ = saved.value("full_draw_replay", false);
            if (mode >= 0 && mode <= 2) replayMode_ = static_cast<ReplayMode>(mode);
            androidSerial_ = saved.value("android_serial", std::string{});
            captureMode_ = saved.value("capture_mode", 0) == 1 ? 1 : 0;
            captureApi_ = saved.value("capture_api", 0) == 1 ? 1 : 0;
            captureDesktopApi_ = std::clamp(saved.value("capture_desktop_api", saved.value("capture_desktop_gl", false) ? 1 : 0), 0, 2);
            glesFullHistory_ = saved.value("gles_full_history", true);
            glesRetainShaderSources_ = saved.value("gles_retain_shader_sources",true);
            glesProgramCache_=saved.value("gles_program_cache",true);glesCompilerWorkers_=saved.value("gles_compiler_workers",8)==4?4:8;
            glesLiveView_ = std::clamp(saved.value("gles_live_view", 0), 0, 5);
            glesLiveMatch_ = saved.value("gles_live_match", std::string{});
            const auto legacyHistoryMiB = saved.value("gles_history_mib", kDefaultGlesHistoryMiB);
            const auto legacyHistorySeconds = saved.value("gles_history_seconds", kDefaultGlesHistorySeconds);
            // Earlier profiles could retain old default values in the custom fields.
            const bool legacyDefaults = (legacyHistoryMiB == 512 || legacyHistoryMiB == 2048) && legacyHistorySeconds == 240;
            const bool migrateCustomLimits = saved.value("gles_custom_history_limits", false) && !legacyDefaults;
            glesHistoryMiB_ = std::clamp(saved.value("gles_history_disk_mib",
                migrateCustomLimits ? legacyHistoryMiB : kDefaultGlesHistoryMiB), 64, 4096);
            glesHistorySeconds_ = std::clamp(saved.value("gles_history_time_seconds",
                migrateCustomLimits ? legacyHistorySeconds : kDefaultGlesHistorySeconds), 10, 1800);
            capturePackage_ = saved.value("capture_package", std::string{});
            captureArguments_ = saved.value("capture_arguments", std::string{});
            captureFrames_ = saved.value("capture_frames", std::string("1-3"));
            captureStyle_ = saved.value("capture_style", 0); captureLength_ = saved.value("capture_length", 3);
            captureExecutable_ = saved.value("capture_executable", std::string{});
            captureWorkingDirectory_ = saved.value("capture_working_directory", std::string{});
            windowsArguments_ = saved.value("windows_arguments", std::string{});
            const auto memory = saved.value("memory_translation", std::string("default"));
            if (memory == "default" || memory == "none" || memory == "remap" || memory == "realign" || memory == "rebind") memoryTranslation_ = memory;
            else LOGW("settings") << "Ignoring unsupported memory translation preference: " << memory;
        } catch (const std::exception& e) { LOGW("settings") << e.what(); }
    }
    RefreshRecoveries();
    editor_.SetLanguageDefinition(GlslLanguage());
    editor_.SetShowWhitespaces(false);
    editor_.SetReadOnly(true);
#ifdef _WIN32
    const auto windows = std::getenv("WINDIR");
    const auto font = std::filesystem::u8path(windows ? windows : "C:/Windows") / "Fonts/consola.ttf";
    if (std::filesystem::is_regular_file(font)) {
        editorFont_ = ImGui::GetIO().Fonts->AddFontFromFileTTF(font.u8string().c_str(), 15.0f * tpl::SystemDpiScale());
        const auto cjk = font.parent_path() / "msyh.ttc";
        if (std::filesystem::is_regular_file(cjk)) {
            ImFontConfig config; config.MergeMode = true;
            ImGui::GetIO().Fonts->AddFontFromFileTTF(cjk.u8string().c_str(), 15.0f * tpl::SystemDpiScale(), &config, ImGui::GetIO().Fonts->GetGlyphRangesChineseFull());
        }
    }
#endif
}
void Workspace::SaveConfiguration() const {
    WriteText(settingsDir_ / "gfxrecon_tools.json", Json(tools_).dump(2));
    WriteText(settingsDir_ / "gfxrecon_preferences.json", Json{{"replay_mode", static_cast<int>(replayMode_)}, {"android_serial", androidSerial_}, {"optimize_replay",optimizeReplay_},{"validation_replay",validationReplay_},{"phone_screen_off",phoneScreenOff_},
        {"full_draw_replay",fullDrawReplay_}, {"memory_translation", memoryTranslation_},
        {"capture_mode", captureMode_}, {"capture_api", captureApi_}, {"capture_desktop_api", captureDesktopApi_},
        {"capture_package", capturePackage_}, {"capture_arguments", captureArguments_},
        {"gles_full_history", glesFullHistory_}, {"gles_retain_shader_sources",glesRetainShaderSources_},
        {"gles_history_disk_mib", glesHistoryMiB_}, {"gles_history_time_seconds", glesHistorySeconds_},
        {"gles_program_cache",glesProgramCache_},{"gles_compiler_workers",glesCompilerWorkers_},
        {"gles_live_view", glesLiveView_}, {"gles_live_match", glesLiveMatch_},
        {"capture_frames", captureFrames_}, {"capture_style", captureStyle_}, {"capture_length", captureLength_}, {"capture_executable", captureExecutable_},
        {"capture_working_directory", captureWorkingDirectory_}, {"windows_arguments", windowsArguments_}}.dump(2));
}
void Workspace::SetFullDrawReplay(bool full) {
    fullDrawReplay_=full;
    try { SaveConfiguration(); } catch(const std::exception& error) { LOGE("settings")<<error.what(); }
}
void Workspace::SetMemoryTranslation(const std::string& mode) {
    if (mode != "default" && mode != "none" && mode != "remap" && mode != "realign" && mode != "rebind")
        throw std::invalid_argument("Unsupported replay memory translation mode");
    if (memoryTranslation_ == mode || Busy()) return;
    memoryTranslation_ = mode; ++selectionGeneration_;
    InvalidateDrawResources(); mesh_.Release(); meshGeneration_ = meshRequestGeneration_ = 0;
    image_.Release(); modifiedImage_.Release(); differenceImage_.Release(); hasComparison_ = false;
    for (auto& [frame, preview] : frameImages_) preview.image.Release();
    frameImages_.clear(); frameStatuses_.clear(); failedFrames_.clear(); thumbnailQueue_.clear();
    pendingDraw_ = false; pendingFrame_ = 0; perfCapabilities_ = Json(); perfResult_ = Json(); perfPlotCache_.clear();
    jobFailed_ = false; status_ = "Replay memory translation: " + mode + ". Render again to apply it.";
    try { SaveConfiguration(); } catch (const std::exception& error) { LOGE("settings") << error.what(); }
}
void Workspace::SetReplayMode(ReplayMode mode) {
    if (replayMode_ != mode) { replayMode_ = mode;InvalidateDrawResources(); perfCapabilities_ = Json(); ++selectionGeneration_; }
}
void Workspace::Shutdown() {
    ShutdownGlesInspection();
    cancel_ = true;
    if (job_.valid()) { try { auto pending = job_.get(); pending.liveSession.reset(); } catch (...) {} }
    liveCapture_.reset();
    if (d3d12Poll_.valid()) { try { (void)d3d12Poll_.get(); } catch (...) {} }
    d3d12Capture_.reset();
    if (glesSession_) {
        try {
            const auto it = tools_.find("adb");
            if (it != tools_.end() && !it->second.empty())
                StopAndroidGles({it->second, glesSession_->serial}, glesSession_->journal);
        } catch (...) {}
        glesSession_.reset();
    }
    image_.Release();
    mesh_.Release();
    modifiedImage_.Release();
    differenceImage_.Release();
    ResetImageDocuments();
    for (auto& [frame, preview] : frameImages_) preview.image.Release();
    frameImages_.clear();
    try { SaveConfiguration(); } catch (const std::exception& e) { LOGE("settings") << e.what(); }
}
bool Workspace::Busy() const { return job_.valid(); }
std::string Workspace::InspectionCacheKey(size_t execution) const {
    if (!capture_ || CachedSha256File(capture_->source) != capture_->fingerprint) return {};
    Json overrides = Json::array();
    for (const auto& [module, file] : activeOverrides_) overrides.push_back({module, CachedSha256File(file)});
    Json backends = Json::array();
    for (const auto* name : {"replay", "replay_apk"}) {
        const auto found = tools_.find(name);
        if (found != tools_.end() && std::filesystem::is_regular_file(std::filesystem::u8path(found->second)))
            backends.push_back({name, CachedSha256File(std::filesystem::u8path(found->second))});
    }
    return Json{{"capture", capture_->fingerprint}, {"source", capture_->source.u8string()}, {"execution", execution},
        {"subdraw", selectedSubdraw_}, {"mesh_instance", meshInstance_}, {"overrides", overrides}, {"tools", tools_}, {"backends", backends},
        {"target", int(replayMode_)}, {"serial", androidSerial_}, {"memory", memoryTranslation_},
        {"optimize", optimizeReplay_}, {"full", fullDrawReplay_}, {"screen_off", phoneScreenOff_}}.dump();
}
void Workspace::CacheInspection(const WorkspaceResult& result) {
    if (result.inspectionCacheKey.empty() || result.failed || result.diagnosticResources.empty()) return;
    uint64_t bytes = 0;
    std::set<std::filesystem::path> files;
    for (const auto& [mode, resources] : result.diagnosticResources)
        for (const auto& resource : resources) files.insert(resource.file);
    std::map<std::filesystem::path, std::string> hashes;
    try { for (const auto& file : files) { bytes += std::filesystem::file_size(file); hashes[file] = CachedSha256File(file); } }
    catch (const std::exception& error) { LOGW("cache") << "Cannot retain draw inspection: " << error.what(); return; }
    // Bound the retained readback working set as well as the number of mesh/document snapshots.
    constexpr uint64_t budget = 128ull * 1024 * 1024;
    if (bytes > budget) return;
    auto snapshot = result;
    for (auto it = inspectionCache_.begin(); it != inspectionCache_.end(); ++it)
        if (it->key == result.inspectionCacheKey) {
            // An additional visualization reuses the original readbacks and
            // does not rebuild geometry. Retain that geometry for revisits.
            if (!snapshot.mesh && snapshot.meshError.empty()) snapshot.mesh = it->result.mesh;
            inspectionCacheBytes_ -= it->bytes; inspectionCache_.erase(it); break;
        }
    inspectionCache_.push_front({result.inspectionCacheKey, std::move(snapshot), bytes, std::move(hashes)}); inspectionCacheBytes_ += bytes;
    while (inspectionCache_.size() > 16 || inspectionCacheBytes_ > budget) {
        inspectionCacheBytes_ -= inspectionCache_.back().bytes; inspectionCache_.pop_back();
    }
}
bool Workspace::RestoreInspection(size_t execution) {
    if (Busy() || validationReplay_) return false;
    try {
        const auto key = InspectionCacheKey(execution);
        if (key.empty()) { inspectionCache_.clear(); inspectionCacheBytes_ = 0; return false; }
        for (auto it = inspectionCache_.begin(); it != inspectionCache_.end(); ++it) {
            if (it->key != key) continue;
            if (!it->result.diagnosticResources.count(drawVisualization_) && !it->result.diagnosticErrors.count(drawVisualization_)) return false;
            for (const auto& [file, hash] : it->hashes) if (CachedSha256File(file) != hash) return false;
            auto result = it->result;
            inspectionCache_.splice(inspectionCache_.begin(), inspectionCache_, it);
            result.selectionGeneration = selectionGeneration_;
            result.message = "Restored draw " + std::to_string(execution) + " from memory (" + result.replayTarget + ")";
            pendingDraw_ = false;
            Start("Restoring cached draw", [result = std::move(result)]() mutable { return std::move(result); }, JobKind::Dump,
                  capture_->executions.at(execution).frame);
            jobExecution_ = static_cast<int>(execution); autoReplayRunning_ = true;
            Poll();
            return true;
        }
    } catch (const std::exception& error) { LOGW("cache") << "Cannot restore draw inspection: " << error.what(); }
    return false;
}
void Workspace::Start(const std::string& name, std::function<WorkspaceResult()> work, JobKind kind, uint32_t frame) {
    if (Busy() && (autoReplayRunning_||CaptureSetupJob(jobName_))) {
        deferredJob_ = DeferredJob{name, std::move(work), kind, frame};
        captureLaunchPending_=captureResumeLaunch_=false;
        cancel_ = true; status_ = name + " queued; cancelling background work."; return;
    }
    if (Busy()) { status_ = "Wait for or cancel the current job before starting another operation."; return; }
    cancel_ = false;
    jobExecution_=-1;
    jobFailed_ = false;
    jobName_ = name;
    perfJob_ = kind == JobKind::Perf;
    status_ = name;
    jobPanels_ = {"Console"};
    jobFrame_ = frame;
    auto panels = [&](std::initializer_list<const char*> names) { for (const auto* panel : names) jobPanels_.emplace_back(panel); };
    switch (kind) {
    case JobKind::Import: panels({"Events", "Pipeline", "Frames"}); break;
    case JobKind::Shader: panels({"Shader", "Resources"}); break;
    case JobKind::Compile: panels({"Shader"}); break;
    case JobKind::Replay: panels({"Frames", "Image"}); break;
    case JobKind::Dump: panels({"Frames", "Image", "Resources", "Pipeline", "Shader", "Mesh"}); break;
    case JobKind::Resource: panels({"Resources", "Image"}); break;
    case JobKind::Capture: panels({"Frames", "Events", "Pipeline"}); break;
    case JobKind::Tools: break;
    case JobKind::Perf: panels({"Perf"}); break;
    }
    CompleteOperation(PanelState::Running, name);
    LOGI("jobs") << "Started: " << name; loggedStatus_ = status_;
    job_ = std::async(std::launch::async, std::move(work));
}
void Workspace::Poll() {
    if (Busy() && perfJob_) {
        std::lock_guard<std::mutex> lock(perfProgressMutex_);
        if (!perfProgress_.empty()) panelStatuses_["Perf"].detail = perfProgress_;
    }
    if (!Busy() || job_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    perfJob_ = false;
    const bool automatic = autoReplayRunning_; autoReplayRunning_ = false;
    try {
        auto result = job_.get();
        const bool validationErrors=result.validationReport.is_object()&&result.validationReport.value("errors",0)>0;
        if (cancel_ && !result.savedCapture) {
            status_ = "Operation cancelled.";
            CompleteOperation(PanelState::Inactive, status_); LOGI("jobs") << status_; loggedStatus_ = status_;
            if (captureInProgress_) { captureInProgress_ = false; captureError_ = status_; }
            captureLaunchPending_=false;
            RefreshRecoveries(); return;
        }
        if (result.selectionGeneration && result.selectionGeneration != selectionGeneration_) {
            status_ = "Job finished for a previous selection; its artifacts were retained.";
            CompleteOperation(PanelState::Inactive, status_); LOGI("jobs") << status_; loggedStatus_ = status_;
            return;
        }
        if(result.imageViewGeneration&&result.imageViewGeneration!=imageViewGeneration_){
            status_="Texture readback finished for a previous image view; its artifact was retained.";CompleteOperation(PanelState::Inactive,status_);return;
        }
        if(result.captureProbe){
            if(result.deviceInfo)deviceInfo_=std::move(result.deviceInfo);
            captureSetupReady_=result.captureSetupReady;captureSetupIssue_=result.captureSetupIssue;captureError_=result.captureSetupError;
            if(!captureSetupReady_){captureLaunchPending_=false;captureRepairOpen_=true;}
            status_=result.message;CompleteOperation(captureSetupReady_?PanelState::Success:PanelState::Failed,status_);
            if(captureSetupReady_){LOGI("capture")<<status_;}else{LOGE("capture")<<status_;}
            loggedStatus_=status_;return;
        }
        if (result.perfOperation) {
            if (result.perfProbe) perfCapabilities_ = std::move(result.perfData);
            else if (!result.perfData.is_null()) { perfResult_ = std::move(result.perfData); perfFitPlots_ = true; perfPlotsInitialized_ = false; perfPlotCache_.clear(); perfSettingsRequest_ = -1; }
            status_ = result.message;
            jobFailed_ = result.failed;
            CompleteOperation(result.failed ? PanelState::Failed : PanelState::Success, status_);
            if (result.failed) { LOGE("perf") << status_; ReportProblem(jobName_,status_); }
            else { LOGI("perf") << status_; }
            if (!result.failed && !result.perfProbe && perfResult_.is_object()) {
                std::string warning;
                for (const auto& run : perfResult_.value("runs", Json::array())) {
                    const auto state = run.value("gpu", Json::object()).value("sustained", Json::object());
                    if (state.value("missed_deadlines", uint64_t(0))) {
                        std::ostringstream text;
                        text.precision(3);
                        text << run.value("variant", "baseline") << ": completed at " << state.value("achieved_fps", 0.0)
                             << " / " << perfResult_.value("policy", Json::object()).value("fps", 0.0)
                             << " FPS (" << state.value("missed_deadlines", uint64_t(0))
                             << " missed deadlines). Measurements retained; comparison deltas suppressed.";
                        const auto message = text.str();
                        LOGW("perf") << message; if (warning.empty()) warning = message;
                    }
                }
                for (const auto& comparison : perfResult_.value("comparisons", Json::array()))
                    if (comparison.value("status", "") != "comparable") {
                        const auto message = "Comparison unavailable: " + comparison.value("reason", "measurement policies differ");
                        LOGW("perf") << message; if (warning.empty()) warning = message;
                    }
                if (!warning.empty()) panelStatuses_["Perf"] = {PanelState::Warning, warning};
            }
            loggedStatus_ = status_;
            return;
        }
        if (result.thumbnailOnly) {
            ImageViewer image;
            if (result.replayImage.extension() == ".png") image.LoadPng(result.replayImage);
            else image.LoadBmp(result.replayImage);
            auto& preview = frameImages_[result.replayFrame]; preview.image.MakeThumbnail(image); image.Release();
            preview.target = result.replayTarget; preview.modified = !result.overrides.empty();
            CompleteOperation(PanelState::Success, result.message); LOGI("jobs") << result.message;
            return;
        }
        if(result.glesSourcesAttached){
            status_=result.message;CompleteOperation(PanelState::Success,status_);drawVisualization_=0;pendingDraw_=selectedExecution_>=0;previewPaused_=false;drawRequestedAt_=std::chrono::steady_clock::now();LOGI("shader")<<status_;return;
        }
        if(result.glesShaderCompile){
            auto found=glesShaderDocuments_.find(result.glesShaderDocument);
            if(found!=glesShaderDocuments_.end())found->second.compiled=result.glesShaderCompiledText;
            status_=result.message;CompleteOperation(PanelState::Success,status_);LOGI("shader")<<status_;return;
        }
        for(const auto& [key,text]:result.glesShaderApplied){auto found=glesShaderDocuments_.find(key);if(found!=glesShaderDocuments_.end()){
            found->second.applied=text;if(text.empty()){found->second.text=found->second.original;found->second.compiled.clear();if(glesShaderDocumentKey_==key){representation_=0;editor_.SetText(found->second.text);glsl_=found->second.text;dirty_=false;readOnly_=true;found->second.readOnly=true;}}
        }}
        if(!result.glesShaderRequestKey.empty()){
            if(result.glesShaderRequest.empty())glesShaderRequests_.erase(result.glesShaderRequestKey);
            else glesShaderRequests_[result.glesShaderRequestKey]=result.glesShaderRequest;
        }
        if(result.inspection){
            for(const auto& document:result.stageDocuments)shaderDocuments_[ShaderKey(document->shaderInfo)]=document;
            if(!HasUnsavedEdits()&&!result.stageDocuments.empty()){
                auto selected=result.stageDocuments.front();
                for(const auto& document:result.stageDocuments)if(inspection::StageName(document->shaderInfo.stage)==inspection::StageName(autoShaderStage_))selected=document;
                ShowShaderDocument(*selected,false);
            }
        }
        if(result.unlockRequired){
            blockedReplay_=result;openReplayUnlock_=true;previewPaused_=true;
            if(validationReport_.is_object()&&validationReport_.value("status",std::string{})=="running")validationReport_={{"status","unavailable"},{"enabled",false},{"message",result.message}};
        }
        if(result.failed){if(!result.validationReport.is_null()){validationReport_=std::move(result.validationReport);resourceTab_=2;resourceTabRequest_=true;focusResources_=true;}status_=result.message;jobFailed_=true;CompleteOperation(PanelState::Failed,status_);LOGE("replay")<<status_;if(!result.unlockRequired)ReportProblem(jobName_,status_);return;}
        if (result.drawPreview && !validationReplay_ && !(capture_ && (capture_->IsGlTrace() || capture_->IsD3D12()))) { CacheInspection(result); displayedInspectionKey_ = result.inspectionCacheKey; }
        if (result.capture) {
            mesh_.Release(); meshGeneration_ = meshRequestGeneration_ = 0; meshInstance_ = 0;
            focusFrames_ = !captureInProgress_;
            // Keep the capture completion modal in front until Open capture is clicked.
            const bool renderableCapture = result.capture->source.extension() == ".gfxr" || result.capture->source.extension() == ".trace";
            focusImage_=!captureInProgress_&&renderableCapture;
            capture_ = std::move(result.capture);
            glesWarmupPending_=capture_->IsGles();
            perfCapabilities_ = Json(); perfResult_ = Json(); perfValidationError_.clear(); perfPlotCache_.clear();
            panelStatuses_["Perf"] = {PanelState::Inactive, capture_->IsD3D12() ? "Performance and GPU counters are unavailable for D3D12." : "Capture changed; probe GPU performance capabilities."};
            session_ = result.session;
            selectedEvent_ = 0; frame_ = 1; inspectedPipeline_ = 0;drawVisualization_=0;preferredGlVisualization_=0;
            displayedDraw_ = -1; pendingDraw_ = false;
            imageView_=0;InvalidateDrawResources();validationReport_=Json();
            shaderDocuments_.clear();executionStatuses_.clear();
            pendingFrame_ = result.deferReplay || !renderableCapture ? 0 : 1; thumbnailQueue_.clear(); failedFrames_.clear(); previewPaused_ = result.deferReplay;
            frameStatuses_.clear();
            for (const auto* panel : {"Shader", "Image", "Resources"}) panelStatuses_[panel] = {};
            filterDirty_ = true;
            shader_ = {}; glsl_.clear(); assembly_.clear(); editor_.SetText("");
            activeOverrides_.clear(); candidate_.clear(); hasComparison_ = false;
            image_.Release(); modifiedImage_.Release(); differenceImage_.Release();
            for (auto& [frame, preview] : frameImages_) preview.image.Release();
            frameImages_.clear();
            reflection_.clear(); lastReplayTarget_.clear();
            capturedSource_.clear(); shaderMetadata_.clear(); exportedGlsl_.clear(); exportedAssembly_.clear();
            resources_.clear(); resourceMode_ = 0; dumpBlock_ = 0;
            if (!capture_->executions.empty()) SelectExecution(0);
            else SelectEvent(0);
            // Import schedules one frame preview. Geometry readback starts only
            // after an explicit draw selection or Mesh/Reload request.
            meshRequestGeneration_ = selectionGeneration_;
        }
        if (!result.versions.empty()) versions_ = std::move(result.versions);
        if (!result.toolReady.empty()) toolReady_ = std::move(result.toolReady);
        if (result.devicesUpdated) {
            devices_ = std::move(result.devices);SelectCaptureDevice(captureSelectFirst_);captureSelectFirst_=false;
            if(!CaptureTargetLocked()&&captureMode_==0&&!captureSerial_.empty())captureInspectPending_=true;
        }
        if (result.deviceInfo) deviceInfo_ = std::move(result.deviceInfo);
        if (result.captureSetupReady) captureSetupReady_ = true;
        if (!result.completedCaptures.empty()) {
            completedCaptures_ = std::move(result.completedCaptures);
            if (glesSession_ && glesFullHistory_) glesHistoryConsumed_ = true;
        }
        if (result.savedCapture) {
            const auto& saved=*result.savedCapture;
            const auto previous=CaptureSaveDestination(saved.source);
            savedCaptures_[saved.source]=saved.destination;
            if(capture_) {
                const auto current=std::filesystem::absolute(capture_->source).lexically_normal();
                if(current==saved.source||current==previous)capture_->source=saved.destination;
            }
            captureError_.clear();
        }
        if (result.liveSession) { liveCapture_ = std::move(result.liveSession); }
        if (result.d3d12Session) {
            d3d12Capture_ = std::move(result.d3d12Session);
            d3d12State_ = d3d12Capture_->State();
            d3d12NextPoll_ = {};
        }
        if (!result.captureRuntimeError.empty()) {
            captureError_ = result.captureRuntimeError;
            captureSetupIssue_ = "runtime";
            captureResumeLaunch_ = false;
            ReportProblem("Capture failed", captureError_);
        }
        if (result.glesSession) { glesSession_ = std::move(result.glesSession); glesHistoryConsumed_ = false; glesLiveStatus_ = Json(); glesLiveMessage_.clear(); glesLiveImage_.clear(); glesLiveRecord_.clear(); glesLiveSelection_.clear(); }
        if (result.glesSession && result.glesSession->liveDiagnostics) openLaunchedLiveSession_ = true;
        if (result.glesSessionEnded) { glesSession_.reset(); glesLiveStatus_ = Json(); glesLiveMessage_.clear(); glesLiveSelection_.clear(); }
        if (!result.glesLiveStatus.is_null()) {
            glesLiveStatus_ = std::move(result.glesLiveStatus);
            glesLiveImage_ = std::move(result.glesLiveImage);
            glesLiveRecord_ = std::move(result.glesLiveRecord);
            if (!result.glesLiveMessage.empty()) glesLiveMessage_ = std::move(result.glesLiveMessage);
        }
        if (!result.replayImage.empty() && !result.meshPreview && (!result.drawPreview || (capture_ && (capture_->IsGlTrace() || capture_->IsD3D12())))) {
            LoadReplayImage(result.replayImage, result.resources, result.depthPreview);
        }
        if(!result.indirectParameters.is_null())indirectParameters_=std::move(result.indirectParameters);
        if (result.replayResult) {
            const bool glDrawPreview = result.drawPreview && capture_ && capture_->IsGlTrace();
            if (glDrawPreview) {
                imageView_ = 0;
                if (!result.glesPostVs) focusImage_ = true;
                executionStatuses_[static_cast<size_t>(result.dumpExecution)] = {PanelState::Success, result.message};
            }
            if (!automatic && !result.meshPreview && !result.drawPreview) focusImage_ = true;
            if (result.drawPreview) { displayedDraw_ = result.dumpExecution; displayedDepthPreview_ = result.depthPreview; }
            else if (!result.meshPreview) displayedDraw_ = -1;
            lastReplayTarget_ = std::move(result.replayTarget);
            if (result.overrides != activeOverrides_) {
                mesh_.Release(); meshGeneration_ = meshRequestGeneration_ = 0;
                for (auto& [frame, preview] : frameImages_) preview.image.Release();
                frameImages_.clear(); thumbnailQueue_.clear(); failedFrames_.clear();
                frameStatuses_.clear();
                InvalidateDrawResources();
            }
            activeOverrides_ = std::move(result.overrides);
            hasComparison_ = !result.modifiedImage.empty();
            if (glDrawPreview) drawVisualization_ = glesDisplayedMode_ = result.glesMode;
            if(glDrawPreview&&(capture_->IsGles()||!result.glesState.empty())){
                if(glesDiagnosticScope_!=result.glesScope){diagnosticResources_.clear();glesDiagnosticImages_.clear();glesDiagnosticReports_.clear();glesOriginalState_=Json::object();glesDiagnosticScope_=result.glesScope;}
                if(result.glesMode==0||glesOriginalState_.empty()){glesOriginalState_=result.glesState;glesOriginalState_.erase("diagnostic");}
                diagnosticResources_[result.glesMode]=result.resources;glesDiagnosticImages_[result.glesMode]=result.replayImage;
                if(result.glesState.contains("diagnostic"))glesDiagnosticReports_[result.glesMode]=result.glesState.at("diagnostic");
                diagnosticSubdraw_=result.glesSubdraw;
                mesh_.Release();meshGeneration_=meshRequestGeneration_=0;
                if (!result.glesPostVs) glesPostVsRequest_.reset();
                glesState_=std::move(result.glesState);
                if(!glesState_.empty()){
                    const auto program=glesState_.value("effective_program",glesState_.value("program",Json::object()));Json interfaceData=Json::object();
                    for(const auto* key:{"attributes","uniforms","uniform_blocks","storage_blocks","outputs"})interfaceData[key]=program.value(key,Json::array());
                    reflection_=interfaceData.dump(2);
                }
                resources_=std::move(result.resources);dumpExecution_=result.dumpExecution;dumpBlock_=result.dumpBlock;
                drawHasInputs_=true;diagnosticExecution_=result.dumpExecution;imageShownGeneration_=selectionGeneration_;
                ResetImageDocuments();
            }
            if(result.dumpExecution>=0 && !(capture_ && capture_->IsGlTrace())){
                resources_=std::move(result.resources);dumpBlock_=result.dumpBlock;dumpExecution_=result.dumpExecution;imageView_=1;
                diagnosticResources_=std::move(result.diagnosticResources);diagnosticErrors_=std::move(result.diagnosticErrors);uvDetail_=std::move(result.uvDetail);
                diagnosticExecution_=result.dumpExecution;diagnosticSubdraw_=selectedSubdraw_;
                imageShownGeneration_=selectionGeneration_;
                if(!diagnosticResources_.empty())resources_=diagnosticResources_.at(diagnosticResources_.count(drawVisualization_)?drawVisualization_:0);
                drawHasInputs_=!result.drawPreview||result.descriptorImages;
                ResetImageDocuments();resourceMode_=0;
            }
        if(!result.validationReport.is_null())validationReport_=std::move(result.validationReport);
            resourceMetadata_ = Json(); resourcePage_ = {};
            resourceTab_ = result.inspection?3:resources_.empty()?0:1; resourceTabRequest_ = true;
            focusResources_ = !resources_.empty() && !result.meshPreview && !result.drawPreview;
            if (hasComparison_) {
                modifiedImage_.LoadBmp(result.modifiedImage);
                differenceImage_.AbsoluteDifference(image_, modifiedImage_);
            }
            if (result.replayFrame && !result.drawPreview && !result.meshPreview) {
                auto& preview = frameImages_[result.replayFrame];
                preview.image.MakeThumbnail(hasComparison_ ? modifiedImage_ : image_);
                preview.target = lastReplayTarget_; preview.modified = !activeOverrides_.empty();
                if (frameImages_.size() > 128) {
                    auto oldest = frameImages_.begin(); if (oldest->first == result.replayFrame) ++oldest;
                    oldest->second.image.Release(); frameImages_.erase(oldest);
                }
            }
        }
        if (!result.candidate.empty()) { candidate_ = result.candidate; candidateText_ = result.candidateText; }
        if(result.shaderReset){
            InvalidateDrawResources();mesh_.Release();meshGeneration_=meshRequestGeneration_=0;
            modifiedImage_.Release();differenceImage_.Release();hasComparison_=false;
            imageView_=0;imageTab_=-1;imageTabRequest_=true;resourceMode_=0;
            if(shader_.module==result.resetShaderModule)ResetShaderText();
        }
        if (!result.resourceImage.empty()) {
            try { if (result.resourceImage.extension() == ".png") resourceImage_.LoadPng(result.resourceImage,resourceMetadata_.value("format",std::string{})); else resourceImage_.LoadBmp(result.resourceImage,resourceMetadata_.value("aspect",std::string{}),resourceMetadata_.value("format",std::string{})); resourceMode_ = 1; focusImage_ = true; }
            catch (const std::exception& error) { resourceImage_.Release(); status_ = error.what(); LOGE("resources") << status_; ReportProblem("Image could not be opened",status_); }
        }
        if (result.mesh) {
            try {
                mesh_.SetData(std::move(result.mesh), capture_ && capture_->IsGles() && glesMeshScreen_);
                meshGeneration_ = selectionGeneration_;
                meshRequestGeneration_=selectionGeneration_;
                LOGI("mesh") << "Geometry loaded: " << mesh_.InputVertexCount() << " input vertices, " << mesh_.ScreenVertexCount() << " post-VS positions. " << mesh_.Diagnostic();
            }
            catch (const std::exception& error) { meshDiagnostic_ = error.what(); LOGW("mesh") << meshDiagnostic_; }
        }
        if (!result.meshError.empty()) { meshDiagnostic_ = result.meshError; meshGeneration_ = 0;meshRequestGeneration_=selectionGeneration_; }
        if(result.mipResource){
            const auto asset=*result.mipResource;resources_.push_back(asset);
            for(auto& [mode,assets]:diagnosticResources_)assets.push_back(asset);
            OpenResource(asset,0,false);
            for(const auto& cached:inspectionCache_)if(cached.key==displayedInspectionKey_){
                auto snapshot=cached.result;snapshot.diagnosticResources=diagnosticResources_;snapshot.resources=resources_;CacheInspection(snapshot);break;
            }
        }
        if (result.resourcePage) { resourcePage_ = std::move(*result.resourcePage); resourceMode_ = 0; resourceTab_=4;resourceTabRequest_=true;focusResources_=true; }
        if(result.shader){shaderDocuments_[ShaderKey(result.shaderInfo)]=std::make_shared<WorkspaceResult>(result);ShowShaderDocument(result,true);}
        else if(!result.text.empty()){LOGI("tools")<<result.text;}
        status_ = result.message;
        if(validationErrors){resourceTab_=2;resourceTabRequest_=true;focusResources_=true;}
        if (!result.captureRuntimeError.empty()) jobFailed_ = true;
        CompleteOperation(validationErrors || !result.captureRuntimeError.empty() ? PanelState::Failed : PanelState::Success, status_);
        if(result.inspection&&result.drawPreview&&!diagnosticResources_.empty()&&
            !diagnosticResources_.count(drawVisualization_)&&!diagnosticErrors_.count(drawVisualization_)){
            pendingDraw_=true;previewPaused_=false;drawRequestedAt_=std::chrono::steady_clock::now();
            if(selectedExecution_>=0)executionStatuses_[selectedExecution_]={PanelState::Running,"Queued requested view"};
        }
        if (captureInProgress_) { captureInProgress_ = false; }
        LOGI("jobs") << status_;
        loggedStatus_ = status_;
    } catch (const AndroidUnlockRequired& e) {
        WorkspaceResult blocked;blocked.unlockRequired=e.state;blocked.selectionGeneration=selectionGeneration_;
        blockedReplay_=std::move(blocked);openReplayUnlock_=true;previewPaused_=true;jobFailed_=true;status_=e.what();
        if(validationReport_.is_object()&&validationReport_.value("status",std::string{})=="running")validationReport_={{"status","unavailable"},{"enabled",false},{"message",status_}};
        CompleteOperation(PanelState::Failed,status_);LOGE("replay")<<status_;loggedStatus_=status_;
    } catch (const DeviceBusy& e) {
        // Another GUI/CLI process holds this phone; nothing on the device was touched.
        jobFailed_ = true; status_ = e.what(); captureError_ = status_;
        CompleteOperation(PanelState::Failed, status_);
        if (captureInProgress_) { captureInProgress_ = false; }
        LOGW("jobs") << status_; loggedStatus_ = status_;
        ReportProblem(jobName_,status_);
    } catch (const std::exception& e) {
        jobFailed_ = !cancel_;
        // A failed diagnostic leaves the previous pixels visible. Keep their
        // mode label accurate, including cancellation during a mode switch.
        if(capture_&&capture_->IsGlTrace()&&(jobName_=="Replaying GLES draw"||jobName_=="Replaying OpenGL draw")&&!pendingDraw_)drawVisualization_=glesDisplayedMode_;
        status_ = e.what(); captureError_ = status_;
        if(validationReport_.is_object()&&validationReport_.value("status",std::string{})=="running")validationReport_={{"status","failed"},{"message",status_}};
        CompleteOperation(cancel_ ? PanelState::Inactive : PanelState::Failed, status_);
        if (automatic && !cancel_) failedFrames_[currentReplayFrame_] = status_;
        if (captureInProgress_) { captureInProgress_ = false; }
        if (cancel_) { LOGI("jobs") << status_; }
        else { LOGE("jobs") << status_; ReportProblem(jobName_,status_); }
        loggedStatus_ = status_;
    }
    RefreshRecoveries();
}
bool Workspace::HasUnsavedEdits() const {
    if(capture_&&capture_->IsGlTrace()){
        for(const auto& entry:glesShaderDocuments_){const auto& document=entry.second;if(document.text!=document.original&&document.text!=document.exported)return true;}
        return false;
    }
    return (glsl_ != originalGlsl_ && glsl_ != exportedGlsl_) || (assembly_ != originalAssembly_ && assembly_ != exportedAssembly_);
}
void Workspace::Open(const std::string& path) {
    if (HasUnsavedEdits()) { status_ = "Export or revert shader edits before opening another document."; return; }
    if (Busy() && (autoReplayRunning_||CaptureSetupJob(jobName_))) {
        captureLaunchPending_=captureResumeLaunch_=false;
        pendingOpen_ = path; deferredJob_.reset(); cancel_ = true; pendingFrame_ = 0; thumbnailQueue_.clear(); return;
    }
    if (Busy() && !(autoReplayRunning_ || CaptureSetupJob(jobName_))) {
        status_ = "Wait for or cancel the current job before opening another document.";
        return;
    }
    RequestDetachLiveInspection();
    if (inspection_) { pendingOpen_ = path; return; }
    auto file = std::filesystem::absolute(std::filesystem::u8path(path));
    auto tools = tools_;
    const bool deferReplay = CaptureSessionActive();
    Start("Opening " + file.filename().u8string(), [this, file, tools, deferReplay] {
        WorkspaceResult r;
        r.session = NewSession(sessionsDir_);
        const auto ext = file.extension().u8string();
        if (ext == ".gfxr" || ext == ".jsonl" || ext == ".trace") {
            r = ImportCapture(file, r.session, tools, &cancel_);
        } else if (ext == ".spv") {
            ShaderStage stage{0, "VK_SHADER_STAGE_FRAGMENT_BIT", "main"};
            r = LoadShaderDocument(file, stage, tools, &cancel_);
        } else if (ext == ".glsl" || ext == ".vert" || ext == ".frag" || ext == ".comp" || ext == ".spvasm") {
            r.shader = true;
            r.shaderInfo = {0, ext == ".vert" ? "VK_SHADER_STAGE_VERTEX_BIT" :
                ext == ".comp" ? "VK_SHADER_STAGE_COMPUTE_BIT" : "VK_SHADER_STAGE_FRAGMENT_BIT", "main"};
            r.shaderPath = file.u8string();
            if (ext == ".spvasm") r.assembly = ReadText(file); else r.text = ReadText(file);
            r.message = "Opened shader document. Use Edit to enable changes.";
        } else throw std::runtime_error("Open a .gfxr, .trace, .jsonl, .spv, GLSL stage file, or .spvasm document");
        r.deferReplay = deferReplay;
        return r;
    }, file.extension() == ".gfxr" || file.extension() == ".jsonl" || file.extension() == ".trace" ? JobKind::Import : JobKind::Shader);
}
void Workspace::SelectEvent(size_t index, bool preserveImages) {
    if (!capture_ || index >= capture_->events.size()) return;
    selectedEvent_ = index;selectedSubdraw_=-1;indirectParameters_=Json();
    objectDetails_=Json();objectLabel_.clear();
    if(!preserveImages){resourceMode_=0;ResetImageDocuments();}
    pendingDraw_ = false;
    if (Busy() && (autoReplayRunning_||jobName_=="Reading GLES texture subresource")) cancel_ = true;
    selectedExecution_ = -1;
    inspectedPipeline_ = 0;
    ++selectionGeneration_;
    glesMeshScreen_ = false;
    glesPostVsRequest_.reset();
    if (!HasUnsavedEdits()) {
        glesShaderDocumentKey_.clear();
        panelStatuses_["Shader"] = {};
        shader_ = {}; glsl_.clear(); assembly_.clear(); originalGlsl_.clear(); originalAssembly_.clear();
        reflection_.clear(); capturedSource_.clear(); shaderMetadata_.clear(); editor_.SetText(""); candidate_.clear();
        dirty_ = false;
    }
    try { arguments_ = capture_->ReadEvent(index).dump(2); }
    catch (const std::exception& e) { arguments_ = e.what(); }
}
void Workspace::SelectExecution(size_t index, bool preview) {
    pendingImageSelection_.reset();
    if (!capture_ || index >= capture_->executions.size()) return;
    if (preview && !Busy() && imageView_ == 1 && displayedDraw_ == static_cast<int>(index) && selectedExecution_ == static_cast<int>(index) &&
        diagnosticExecution_ == static_cast<int>(index) && imageShownGeneration_ == selectionGeneration_ &&
        ExecutionState(index) == PanelState::Success && !validationReplay_) {
        try { const auto key = InspectionCacheKey(index); if (!key.empty() && key == displayedInspectionKey_ &&
            (diagnosticResources_.count(drawVisualization_) || diagnosticErrors_.count(drawVisualization_))) return; } catch (...) {}
    }
    if(preview&&selectedExecution_>=0&&ExecutionState(selectedExecution_)==PanelState::Running)executionStatuses_[selectedExecution_]={PanelState::Inactive,"Superseded by a new selection"};
    if(!shader_.stage.empty())autoShaderStage_=shader_.stage;
    SelectEvent(capture_->executions[index].event,preview);
    selectedExecution_ = static_cast<int>(index);
    revealExecution_ = true;
    revealPipeline_=true;
    if (capture_->IsD3D12()) {
        if (preview) {
            InvalidateDrawResources();
            image_.Release();
            mesh_.Release();meshGeneration_=0;meshInstance_=0;
            imageView_ = 1;
            const auto& selected=capture_->executions[index];
            if(selected.d3d12Dump && capture_->source.extension()==".gfxr" && !CaptureSessionActive() && ToolAvailable("d3d12_tools")){
                pendingDraw_=true;drawRequestedAt_=std::chrono::steady_clock::now();pendingFrame_=0;
                executionStatuses_[index]={PanelState::Running,"Queued D3D12 draw readback"};
            }else{
                status_=selected.unavailable.empty()?"D3D12 readback requires the replay tool and original capture.":selected.unavailable;
                executionStatuses_[index]={PanelState::Inactive,status_};
            }
        }
        return;
    }
    if (preview && capture_->IsGlTrace()) {
        image_.Release(); InvalidateDrawResources();
        drawVisualization_ = capture_->events[selectedEvent_].name.find("Draw") != std::string::npos ? preferredGlVisualization_ : 0;
        imageView_=0;pendingFrame_=0;previewPaused_=false;
        pendingDraw_=true; drawRequestedAt_=std::chrono::steady_clock::now();
        executionStatuses_[index]={PanelState::Running,"Queued OpenGL draw replay"};
        return;
    }
    if (preview && !CaptureSessionActive() && capture_->source.extension() == ".gfxr") {
        imageView_=1;
        if (RestoreInspection(index)) return;
        pendingDraw_ = true; drawRequestedAt_ = std::chrono::steady_clock::now();
        executionStatuses_[index]={PanelState::Running,"Queued draw inspection"};
        status_ = "Selected block " + std::to_string(capture_->events[selectedEvent_].block) + "; inspecting draw outputs.";
    }
}
void Workspace::SetDrawVisualization(int mode,int subdraw){
    if(!capture_||selectedExecution_<0||mode<0||mode>5||subdraw< -1)return;
    if(capture_->IsGlTrace()){
        const bool device=capture_->IsGles();
        if(!device&&subdraw>=0)return;
        if (selectedSubdraw_ == subdraw && drawVisualization_ == mode) {
            preferredGlVisualization_ = mode;
            return;
        }
        if(mode){const auto capability=glesState_.value("diagnostic_capabilities",Json::object());const auto modes=capability.value("modes",Json::array());if(std::find(modes.begin(),modes.end(),Json(mode))==modes.end()){ReportProblem("OpenGL diagnostic unavailable",mode==4?capability.value("uv_unavailable",capability.value("unavailable",std::string("UV metadata unavailable"))):capability.value("unavailable",std::string("Replay this draw to read its diagnostic support")),"gles-diagnostic");return;}}
        if (drawVisualization_ != mode) preferredGlVisualization_ = mode;
        if(imageTab_>=0&&imageTab_<int(imageTabs_.size()))pendingImageSelection_=imageTabs_[imageTab_].metadata;
        const bool sameSubdraw=selectedSubdraw_==subdraw;if(Busy())cancel_=true;selectedSubdraw_=subdraw;drawVisualization_=mode;++selectionGeneration_;
        if(sameSubdraw&&glesDiagnosticImages_.count(mode)&&diagnosticResources_.count(mode)){
            resources_=diagnosticResources_.at(mode);glesState_=glesOriginalState_;if(mode&&glesDiagnosticReports_.count(mode))glesState_["diagnostic"]=glesDiagnosticReports_.at(mode);
            const auto& file=glesDiagnosticImages_.at(mode);
            const auto primary=std::find_if(resources_.begin(),resources_.end(),[&](const auto& asset){return asset.file==file;});
            if(!device)displayedDepthPreview_=primary!=resources_.end()&&primary->metadata.value("aspect",std::string{})=="DEPTH";
            if(!file.empty())LoadReplayImage(file, resources_, displayedDepthPreview_);
            glesDisplayedMode_=mode;ResetImageDocuments();imageShownGeneration_=selectionGeneration_;pendingDraw_=false;
            status_="Loaded cached OpenGL display mode.";return;
        }
        if(!sameSubdraw)InvalidateDrawResources();
        pendingDraw_=true;previewPaused_=false;imageView_=0;drawRequestedAt_=std::chrono::steady_clock::now();
        executionStatuses_[selectedExecution_]={PanelState::Running,"Queued OpenGL diagnostic replay"};return;
    }
    if(drawVisualization_==mode&&selectedSubdraw_==subdraw)return;
    if(imageTab_>=0&&imageTab_<int(imageTabs_.size()))pendingImageSelection_=imageTabs_[imageTab_].metadata;
    drawVisualization_=mode;
    if(selectedSubdraw_==subdraw){
        if(imageShownGeneration_==selectionGeneration_&&diagnosticExecution_==selectedExecution_&&diagnosticSubdraw_==subdraw&&
            (diagnosticResources_.count(mode)||diagnosticErrors_.count(mode))){ShowDrawVisualization();return;}
        // Let an in-flight query finish; Poll queues the latest missing mode.
        if(pendingDraw_||(Busy()&&autoReplayRunning_))return;
        if(capture_->source.extension()==".gfxr"){
            pendingDraw_=true;previewPaused_=false;imageView_=1;drawRequestedAt_=std::chrono::steady_clock::now();
            executionStatuses_[selectedExecution_]={PanelState::Running,"Queued draw visualization"};
        }
        return;
    }
    selectedSubdraw_=subdraw;++selectionGeneration_;imageView_=1;
    if(Busy()&&autoReplayRunning_)cancel_=true;
    if(capture_->source.extension()==".gfxr"){pendingDraw_=true;previewPaused_=false;drawRequestedAt_=std::chrono::steady_clock::now();executionStatuses_[selectedExecution_]={PanelState::Running,"Queued draw visualization"};}
}
void Workspace::ShowDrawVisualization(){
    const auto found=diagnosticResources_.find(drawVisualization_);
    resources_=found!=diagnosticResources_.end()?found->second:diagnosticResources_.at(0);
    ResetImageDocuments();resourceMode_=0;imageView_=1;
}
void Workspace::ProbeTools() {
    const auto tools = tools_;
    Start("Checking configured tools", [this, tools] {
        WorkspaceResult r;
        r.versions = ProbeToolVersions(tools, r.toolReady, &cancel_);
        r.message = "Tool checks complete. Offline navigation does not require replay.";
        return r;
    });
}
void Workspace::RefreshToolAvailability() {
    toolReady_ = ToolAvailability(tools_);
}
bool Workspace::ToolAvailable(const std::string& name) const {
    const auto found = toolReady_.find(name); return found != toolReady_.end() && found->second;
}
void Workspace::ShowShaderDocument(const WorkspaceResult& document,bool focus){
            shaderSelectionGeneration_ = selectionGeneration_;
            shader_ = document.shaderInfo;
            shaderPath_ = document.shaderPath;
            candidate_.clear();
            glsl_ = originalGlsl_ = document.text;
            assembly_ = originalAssembly_ = document.assembly;
            reflection_ = document.reflection;
            capturedSource_ = document.capturedSource; shaderMetadata_ = document.shaderMetadata;
            shaderEditLimitation_ = document.shaderEditLimitation;
            exportedGlsl_ = glsl_; exportedAssembly_ = assembly_;
            readOnly_ = true; dirty_ = false;
            representation_ = glsl_.empty() ? 1 : 0;
            editor_.SetLanguageDefinition(representation_ ? SpirvLanguage() : GlslLanguage());
            editor_.SetReadOnly(true);
            editor_.SetText(representation_ ? assembly_ : glsl_);
            resetShaderScroll_ = true;
            if(focus){focusShader_=true;resourceTab_=0;resourceTabRequest_=true;}
}
void Workspace::LoadShader(const ShaderStage& stage) {
    if (capture_ && capture_->IsD3D12()) {
        if (Busy() || HasUnsavedEdits()) return;
        const auto path = session_ / "shaders" / ("sh" + std::to_string(stage.module) + D3D12ShaderExtension(stage.stage));
        const auto generation = selectionGeneration_;
        const auto limitation = capture_->ModuleEditLimitation(stage.module);
        Start("Reading D3D12 shader bytecode", [this, path, stage, generation, limitation] {
            WorkspaceResult result;
            result.shader = true; result.shaderInfo = stage; result.selectionGeneration = generation;
            result.shaderEditLimitation = limitation;
            Json metadata{{"pipeline_state", stage.module}, {"stage", stage.stage}, {"editable", false}};
            if (!std::filesystem::is_regular_file(path) || D3D12ShaderExtension(stage.stage).empty()) {
                metadata["unavailable"] = "This shader stage was not extracted by the pinned backend.";
                result.message = metadata["unavailable"].get<std::string>();
            } else {
                result.shaderPath = path.u8string();
                metadata["bytes"] = std::filesystem::file_size(path);
                metadata["sha256"] = Sha256File(path, &cancel_);
                std::ifstream stream(path, std::ios::binary);
                unsigned char buffer[512]; stream.read(reinterpret_cast<char*>(buffer), sizeof(buffer));
                const auto count = static_cast<size_t>(stream.gcount());
                metadata["container"] = count >= 4 && std::memcmp(buffer, "DXBC", 4) == 0 ? "DXBC container" : "unidentified bytecode";
                constexpr char hex[] = "0123456789abcdef";
                std::string preview;
                for (size_t i = 0; i < count; ++i) {
                    preview += hex[buffer[i] >> 4]; preview += hex[buffer[i] & 15]; preview += (i % 16 == 15) ? '\n' : ' ';
                }
                metadata["hex_preview"] = preview;
                result.assembly = preview;
                result.message = "Read-only captured D3D12 shader bytecode.";
            }
            result.shaderMetadata = metadata.dump(2);
            return result;
        }, JobKind::Shader);
        return;
    }
    if(capture_&&capture_->IsGlTrace()){
        glesShaderStage_=inspection::StageName(stage.stage);glesShaderDocumentKey_.clear();focusShader_=true;return;
    }

    if (HasUnsavedEdits()) { status_ = "Export or revert current edits before selecting another shader."; return; }
    autoShaderStage_=stage.stage;
    const auto cached=shaderDocuments_.find(ShaderKey(stage));
    if(cached!=shaderDocuments_.end()){if(Busy()&&autoReplayRunning_&&jobExecution_<0)cancel_=true;ShowShaderDocument(*cached->second,true);return;}
    if(Busy()&&autoReplayRunning_&&jobExecution_==selectedExecution_){focusShader_=true;return;}
    const auto path = session_ / "shaders" / ("sh" + std::to_string(stage.module));
    if (!std::filesystem::is_regular_file(path)) {
        status_ = "No extracted binary for this module. Inline/library paths are not enabled.";
        panelStatuses_["Shader"] = {PanelState::Failed, status_}; jobFailed_ = true; return;
    }
    if (Busy() && !autoReplayRunning_) return;
    const auto tools = tools_;
    const auto generation = selectionGeneration_;
    const auto limitation = capture_ ? capture_->ModuleEditLimitation(stage.module) : "";
    Start("Reconstructing shader", [this, path, stage, tools, generation, limitation] {
        auto r = LoadShaderDocument(path, stage, tools, &cancel_); r.selectionGeneration = generation; r.shaderEditLimitation = limitation; return r;
    }, JobKind::Shader);
}
void Workspace::CompileShader() {
    if(capture_&&capture_->IsGlTrace()){EditGlShader(0);return;}
    if (representation_ >= 2) { status_ = "Choose editable GLSL or SPIR-V assembly before compiling."; return; }
    if (capture_ && shader_.module) {
        const auto reason = capture_->ModuleEditLimitation(shader_.module);
        if (!reason.empty()) { status_ = reason; return; }
    }
    const auto text = editor_.GetText();
    const auto tools = tools_;
    const auto shader = shader_;
    const bool assembly = representation_ == 1;
    const auto original = std::filesystem::u8path(shaderPath_);
    const auto generation = selectionGeneration_;
    Start("Compiling and validating candidate shader", [this, text, tools, shader, assembly, original, generation] {
        WorkspaceResult r;
        r.selectionGeneration = generation;
        auto revision = NewSession(sessionsDir_) / "candidate";
        std::filesystem::create_directories(revision);
        const auto source = revision / (assembly ? "shader.spvasm" : "shader.glsl");
        const auto binary = revision / ("sh" + std::to_string(shader.module));
        WriteText(source, text);
        gfx::CompileShader(source, shader, binary, tools, &cancel_);
        if (shader.module) CheckShaderInterface(original, binary, shader.entry);
        r.candidate = binary; r.candidateText = text;
        r.message = "Candidate compiled and validated: " + binary.u8string();
        return r;
    }, JobKind::Compile);
}
void Workspace::ResetShaderText(){
    glsl_=originalGlsl_;assembly_=originalAssembly_;exportedGlsl_=glsl_;exportedAssembly_=assembly_;
    editor_.SetText(representation_==0?glsl_:representation_==1?assembly_:representation_==2?capturedSource_:shaderMetadata_);
    editor_.SetReadOnly(true);readOnly_=true;dirty_=false;candidate_.clear();candidateText_.clear();resetShaderScroll_=true;
}
void Workspace::ResetShader(){
    if(capture_&&capture_->IsGlTrace()){EditGlShader(2);return;}
    if(Busy()||CaptureSessionActive())return;
    if(!capture_||capture_->source.extension()!=".gfxr"||!shader_.module){ResetShaderText();status_="Shader reset to original text.";return;}
    const auto capture=capture_;const auto tools=tools_;const auto mode=replayMode_;const auto serial=androidSerial_;
    const auto module=shader_.module;auto overrides=activeOverrides_;overrides.erase(module);
    const auto frame=frame_>0?static_cast<uint32_t>(frame_):selectedExecution_>=0?capture->executions[selectedExecution_].frame:1u;
    const auto generation=++selectionGeneration_;const auto optimize=optimizeReplay_;const auto validation=validationReplay_;const auto screenOff=phoneScreenOff_; const auto memoryTranslation=memoryTranslation_;
    pendingDraw_=false;pendingFrame_=0;
    Start("Resetting shader and replaying original module",[this,capture,tools,mode,serial,module,overrides,frame,generation,optimize,validation,screenOff,memoryTranslation]{
        WorkspaceResult r;r.selectionGeneration=generation;r.replayFrame=frame;r.retryReplay=true;r.retryShaderReset=true;r.resetShaderModule=module;
        try{
#ifdef IMGUI_TEMPLATE_TESTS
            if(std::getenv("GFXRECON_GUI_TEST_RESET_FAILURE"))throw std::runtime_error("Simulated reset replay failure");
            if(std::getenv("GFXRECON_GUI_TEST_LOCKED_REPLAY"))throw AndroidUnlockRequired(ParseAndroidLockState("KeyguardServiceDelegate\n showing=true\n secure=true","test-phone"));
#endif
            const auto target=ResolveReplayTarget(mode,capture->android,serial,tools.at("adb"),&cancel_);
            ReplayRequest request;request.capture=capture->source;request.output=NewSession(sessionsDir_);request.frame=frame;
            request.memoryTranslation = memoryTranslation;
            request.cacheDirectory=sessionsDir_.parent_path()/"replay-cache";request.expectedCaptureHash=capture->fingerprint;request.selectionGeneration=generation;
            request.overrides=overrides;request.optimize=optimize;request.validation=validation;request.screenOff=screenOff&&target.android;request.reuseArtifacts=false;
            if(validation)request.timeout=std::chrono::seconds(600);
            const auto result=ReplayCapture(request,target,tools,&cancel_);
            if(result.validationReport.is_object()&&result.validationReport.value("errors",0)>0){r.failed=true;r.message="Shader reset replay reported Vulkan validation errors; current edits were retained.";r.validationReport=result.validationReport;return r;}
            r.replayResult=true;r.shaderReset=true;r.replayImage=result.image;r.replayTarget=result.target;r.overrides=overrides;r.validationReport=result.validationReport;
            r.message="Shader reset to captured original and replayed. Artifacts: "+request.output.u8string();
        }catch(const AndroidUnlockRequired& error){r.failed=true;r.message=error.what();r.unlockRequired=error.state;}
        return r;
    },JobKind::Dump,frame);
}
void Workspace::Draw() {
    Poll(); PollLiveCapture(); PollGlesInspection(); DrawOpenGlesInspection();
    DrawEvents();
    if (inspection_) {
        for (const char* dock : {"Pipeline", "Resources", "Mesh"}) {
            if (ImGui::Begin(dock)) ImGui::TextDisabled("Available in offline inspection.");
            ImGui::End();
        }
    } else {
        DrawPipeline(); DrawResources(); DrawMesh(); DrawFrames();
    }
    DrawShader(); DrawReplayDeviceDialog();
    DrawCapture();
    DrawImages();
    DrawReplayUnlock();
    DrawPerformance();
    if (!inspection_) ScheduleFrameReplay();
}
void Workspace::DrawReplayUnlock(){
    if(openReplayUnlock_){ImGui::OpenPopup("Unlock Android device");openReplayUnlock_=false;}
    const float width=ImGui::GetFontSize()*30;
    ImGui::SetNextWindowSize(ImVec2(width,0),ImGuiCond_Appearing);
    ImGui::SetNextWindowSizeConstraints(ImVec2(width,0),ImVec2(width,ImGui::GetMainViewport()->WorkSize.y*.9f));
    if(!ImGui::BeginPopupModal("Unlock Android device",nullptr,ImGuiWindowFlags_AlwaysAutoResize))return;
    if(!blockedReplay_||blockedReplay_->selectionGeneration!=selectionGeneration_){blockedReplay_.reset();ImGui::CloseCurrentPopup();ImGui::EndPopup();return;}
    const auto state=*blockedReplay_->unlockRequired;
    ImGui::TextWrapped("%s",state.known?("Phone "+state.serial+" is locked.").c_str():("Cannot confirm that phone "+state.serial+" is unlocked.").c_str());
    ImGui::TextWrapped("Unlock the phone to replay this capture. You can continue inspecting captured data while it is locked.");
    if(state.secureKnown&&state.secure)ImGui::TextDisabled("Secure lock: unlock on the phone.");
    else if(state.dismissAttempted)ImGui::TextWrapped("Automatic dismissal did not unlock the phone. Please unlock it manually.");
    if(blockedReplay_->retryReplay){
        ImGui::BeginDisabled(Busy());
        if(ImGui::Button("Retry replay")){
            const auto request=*blockedReplay_;blockedReplay_.reset();ImGui::CloseCurrentPopup();previewPaused_=false;
            if(request.retryShaderReset)ResetShader();
            else{ReplayFrame(request.retryDump,request.retryRevert,request.replayFrame,false,request.meshPreview,request.drawPreview,request.descriptorImages,true);
                autoReplayRunning_=Busy();currentReplayFrame_=request.replayFrame;}
        }
        ImGui::EndDisabled();ImGui::SameLine();
    }
    if(ImGui::Button("Continue inspecting")){blockedReplay_.reset();ImGui::CloseCurrentPopup();}
    ImGui::EndPopup();
}
void Workspace::LoadReplayImage(const std::filesystem::path& file,
                                const std::vector<ResourceArtifact>& resources, bool depthPreview) {
    const auto primary=std::find_if(resources.begin(),resources.end(),[&](const auto& asset){return asset.file==file;});
    const auto metadata=primary==resources.end()?Json::object():primary->metadata;
    const auto aspect=metadata.value("aspect",depthPreview?std::string("DEPTH"):std::string{});
    if (file.extension() == ".png")
        image_.LoadPng(file,ImageDisplayFormat(metadata),aspect,metadata.value("readback_format",std::string{}));
    else image_.LoadBmp(file,aspect,ImageDisplayFormat(metadata));
}

void Workspace::ReplayOpenGlFrame(uint32_t frame, int execution, const Json& shaderOverride,
                                  const std::map<std::string,std::string>& applied) {
    const auto capture = capture_;
    const auto apitrace = tools_.at("apitrace");
    const auto generation = selectionGeneration_;
    const auto diagnostic = execution >= 0 ? drawVisualization_ : 0;
    const auto name = execution >= 0 ? "Replaying OpenGL draw" : "Replaying OpenGL frame";
    const auto requestKey = execution < 0 ? std::string{} :
        capture->fingerprint + ":" + std::to_string(SelectGlesReplay(*capture, frame, execution).call);
    auto effective = shaderOverride;
    if (execution >= 0 && applied.empty() && effective.empty()) {
        const auto found = glesShaderRequests_.find(requestKey);
        if (found != glesShaderRequests_.end()) effective = found->second;
    }
    Start(name, [this, capture, apitrace, frame, execution, generation, diagnostic, requestKey, effective, applied] {
        const auto selection = SelectGlesReplay(*capture, frame, execution);
        const auto retrace = FindGlRetrace(apitrace);
        const auto cache = sessionsDir_.parent_path() / "replay-cache";
        auto result = effective.empty() ? ReplayGlesTrace(*capture, selection, retrace, cache, &cancel_, diagnostic, true) :
                                          ReplayOpenGlShaderOverride(*capture, selection, retrace, cache, effective, &cancel_);
        if (!effective.empty()) {
            CheckOpenGlShaderResult(result);
            result.pipeline["diagnostic_capabilities"] = {{"modes", Json::array()},
                {"unavailable", "Reset the shader override to use draw diagnostics."}};
        }
        WorkspaceResult replay;
        replay.selectionGeneration = generation;
        replay.replayResult = true;
        replay.replayFrame = selection.frame;
        replay.replayImage = result.image;
        replay.replayTarget = "Local glretrace / call " + std::to_string(selection.call);
        replay.message = std::string(result.depthPreview ? "OpenGL depth preview for call " : "OpenGL preview for call ") + std::to_string(selection.call);
        if (!result.diagnosticUnavailable.empty())
            replay.message += ". Showing Original. " + result.diagnosticUnavailable;
        if (selection.draw) {
            replay.glesMode = effective.empty() && result.diagnosticUnavailable.empty() ? diagnostic : 0;
            if (result.pipeline.empty())
                replay.message += ". Full draw inspection requires the Inspector glretrace and an OpenGL 3.3 or newer replay context.";
            replay.drawPreview = true;
            replay.dumpExecution = execution;
            replay.depthPreview = result.depthPreview;
            replay.dumpBlock = capture->events.at(capture->executions.at(execution).event).block;
            replay.glesState = result.pipeline;
            replay.resources = result.resources;
            replay.glesScope = Sha256Text(requestKey + effective.dump());
            replay.glesShaderApplied = applied;
            if (!applied.empty()) {
                replay.glesShaderRequestKey = requestKey;
                replay.glesShaderRequest = effective;
                replay.message = effective.empty() ? "Restored captured OpenGL shaders for call " : "Replayed OpenGL shader override for call ";
                replay.message += std::to_string(selection.call);
            }
        }
        return replay;
    }, execution >= 0 ? JobKind::Dump : JobKind::Replay, execution >= 0 ? 0 : frame);
    if (execution >= 0 && Busy() && jobName_ == name) jobExecution_ = execution;
}

void Workspace::ReplayGlesFrame(uint32_t requestedFrame, int execution,const Json& shaderOverride,const std::map<std::string,std::string>& applied,bool postVs) {
    if (!capture_ || !capture_->IsGles()) return;
    if(postVs)drawVisualization_=0;
    const auto capture = capture_;
    const auto tools = tools_;
    const auto generation = selectionGeneration_;
    const auto frame = requestedFrame ? requestedFrame : static_cast<uint32_t>(std::max(1, frame_));
    const auto serial = androidSerial_;
    const auto mode = replayMode_;
    const auto selection=SelectGlesReplay(*capture,frame,execution);
    const auto requestKey=capture->fingerprint+":"+std::to_string(selection.call);
    auto effective=shaderOverride;
    const auto meshInstance=meshInstance_;
    const auto subdraw=selectedSubdraw_;
    const auto diagnostic=execution>=0&&!postVs?drawVisualization_:0;
    if(applied.empty()&&effective.empty()){const auto found=glesShaderRequests_.find(requestKey);if(found!=glesShaderRequests_.end())effective=found->second;}
    const auto displayScope=Sha256Text(capture->fingerprint+":"+std::to_string(selection.call)+":"+std::to_string(subdraw)+":"+effective.dump());
    std::vector<ResourceArtifact> inputViews;if(displayScope==glesDiagnosticScope_)for(const auto& asset:resources_)if(asset.metadata.value("category",std::string{})=="input")inputViews.push_back(asset);
    auto replaySettings=GlesReplaySettings();replaySettings.warmOnOpen=glesWarmupPending_&&glesProgramCache_;glesWarmupPending_=false;
    Start(execution >= 0 ? "Replaying GLES draw" : "Replaying GLES frame", [this, capture, tools, generation, frame, execution, serial, mode,effective,applied,requestKey,meshInstance,postVs,subdraw,diagnostic,displayScope,inputViews,replaySettings] {
        const auto selected = SelectGlesReplay(*capture, frame, execution);
        const auto api = tools.find("apitrace");
        const auto exe = api == tools.end() ? std::string{} : FindExecutablePath(api->second);
#ifdef _WIN32
        const auto retrace = std::filesystem::u8path(exe).parent_path() / "glretrace.exe";
#else
        const auto retrace = std::filesystem::u8path(exe).parent_path() / "glretrace";
#endif
        const bool deviceReplay = mode != ReplayMode::Local;
        const auto replay = [&] {
            if (deviceReplay) {
                const auto target = ResolveReplayTarget(ReplayMode::Android, true, serial, tools.at("adb"), &cancel_);
                auto options=replaySettings;options.shaderOverride=effective;options.meshInstance=meshInstance;options.postVs=postVs;options.subdraw=execution>=0?subdraw:-1;options.diagnostic=diagnostic;
                options.allowDiagnosticFallback=true;
                return ReplayGlesTraceAndroid(*capture, selected, {tools.at("adb"), target.serial, &cancel_},
                    std::nullopt, std::filesystem::u8path(tools.at("gles_retrace")), sessionsDir_.parent_path() / "replay-cache",options);
            }
            if(!effective.empty())throw std::runtime_error("GLES shader edits require the owned Android replay backend");
            return ReplayGlesTrace(*capture, selected, retrace, sessionsDir_.parent_path() / "replay-cache", &cancel_);
        }();
        WorkspaceResult r;
        r.selectionGeneration = generation;
        r.glesPostVs = postVs;
        r.glesShaderApplied=applied;
        r.glesMode=deviceReplay&&!postVs&&replay.diagnosticUnavailable.empty()?diagnostic:0;
        r.glesSubdraw=subdraw;r.glesScope=displayScope;
        if(!applied.empty()){r.glesShaderRequestKey=requestKey;r.glesShaderRequest=effective;}
        r.replayResult = true; r.replayFrame = selected.frame; r.replayImage = replay.image;
        r.replayTarget = std::string(deviceReplay ? "Owned Android EGL replay / call " : "Local glretrace / call ") + std::to_string(selected.call);
        r.message = std::string(replay.cacheHit ? "Loaded cached replay of " : "Replayed ") +
            (selected.draw ? "draw " : "frame ") + std::to_string(selected.draw ? selected.call : selected.frame) + ".";
        if(!replay.programCache.empty()&&(!replay.cacheHit||replay.timings.contains("runner_ms"))){
            const auto workers=replay.programCache.value("workers",0u);
            if(workers)r.message+=" Warmed "+std::to_string(replay.programCache.value("ready_programs",0u))+" programs with "+std::to_string(workers)+" compiler processes.";
            else if(!replay.cacheHit&&replay.programCache.value("binary_loads",0u))r.message+=" Reused prepared program binaries.";
        }
        if (replay.timings.contains("state_cache_fallback"))
            r.message += " Replayed startup history (" + replay.timings.at("state_cache_fallback").get<std::string>() + ").";
        if (!replay.diagnosticUnavailable.empty())
            r.message += " Showing Original. " + replay.diagnosticUnavailable;
        if(selected.draw&&subdraw>=0){r.message+=" Subdraw "+std::to_string(subdraw)+" (preceding commands preserved).";r.replayTarget+=" / subdraw "+std::to_string(subdraw);}
        // Do not label a selected-draw output as the completed frame thumbnail.
        if (selected.draw) {
            r.glesState=replay.pipeline;
            r.drawPreview = true; r.dumpExecution = execution;
            r.dumpBlock=capture->events[capture->executions.at(execution).event].block;
            r.resources=replay.resources;r.descriptorImages=true;
            for(const auto& asset:inputViews)if(std::none_of(r.resources.begin(),r.resources.end(),[&](const auto& other){return ImageBindingKey(other.metadata)==ImageBindingKey(asset.metadata)&&other.metadata.value("mipLevel",0u)==asset.metadata.value("mipLevel",0u);}))r.resources.push_back(asset);
            if(!replay.unavailable.empty())r.message+=" Some resource formats are unavailable; see replay inspection metadata.";
        }
        return r;
    }, execution >= 0 ? JobKind::Dump : JobKind::Replay, frame);
    if (execution >= 0 && Busy() && jobName_ == "Replaying GLES draw") jobExecution_ = execution;
}
void Workspace::ReplayFrame(bool dump, bool revert, uint32_t requestedFrame, bool thumbnailOnly, bool meshPreview, bool drawPreview, bool descriptorImages, bool fresh) {
    if (!capture_ || capture_->source.extension() != ".gfxr") { status_ = "Replay requires the original .gfxr capture."; return; }
    if (capture_->IsD3D12()) {
        const auto capture = capture_;
        const auto tools = tools_;
        const auto execution=selectedExecution_;
        const auto frame = requestedFrame ? requestedFrame : dump&&execution>=0 ? capture->executions.at(execution).frame : static_cast<uint32_t>(std::max(1, frame_));
        const auto generation = selectionGeneration_;
        if (revert) { status_ = "Shader overrides are unavailable for D3D12 captures."; return; }
        if (dump && (execution<0 || !capture->executions.at(execution).d3d12Dump)) { status_="Select an addressable D3D12 execution for readback.";return; }
        const auto selector=dump?capture->DumpRequest(static_cast<size_t>(execution)):Json{};
        const auto instance=meshInstance_;
        const auto validate=d3d12ValidationReplay_;
        Start(dump?"Reading D3D12 draw resources":"Rendering D3D12 frame " + std::to_string(frame),
              [this, capture, tools, frame, generation, thumbnailOnly, dump, execution, selector, instance, validate] {
            ReplayRequest request;
            request.capture = capture->source; request.expectedCaptureHash = capture->fingerprint;
            request.output = NewSession(sessionsDir_); request.frame = frame; request.d3d12 = true;
            request.timeout = std::chrono::minutes(5);request.dump=selector;request.validation=validate;
            WorkspaceResult result;result.selectionGeneration=generation;
            ReplayResult replay;
            try{replay=ReplayCapture(request, {}, tools, &cancel_);}
            catch(const std::exception& error){
                if(!validate||cancel_.load())throw;
                std::ifstream in(request.output/"validation.json");
                if(!in)throw;
                result.validationReport=Json::parse(in);result.failed=true;result.message=error.what();return result;
            }
            result.replayResult=true;result.replayFrame=frame;result.replayImage=replay.image;
            result.replayTarget=replay.target;result.thumbnailOnly=thumbnailOnly;
            result.validationReport=replay.validationReport;
            if(dump){
                result.drawPreview=true;result.dumpExecution=execution;
                result.inspection=true;
                result.dumpBlock=capture->events.at(capture->executions.at(execution).event).block;
                result.descriptorImages=true;
                result.mesh=std::make_shared<MeshData>(ReadD3D12MeshData(*capture,execution,replay.resources,instance,&cancel_));
                result.mesh->target=replay.target;
                result.resources=std::move(replay.resources);
            }
            result.message=dump?"D3D12 selected-draw resources ready":"D3D12 frame " + std::to_string(frame) + " rendered on " + replay.target;
            return result;
        }, dump?JobKind::Dump:JobKind::Replay, dump?0:frame);
        if(dump&&Busy()&&jobName_=="Reading D3D12 draw resources")jobExecution_=execution;
        return;
    }
    const auto capture = capture_;
    const auto tools = tools_;
    const auto mode = replayMode_;
    const auto serial = androidSerial_;
    const auto optimize = optimizeReplay_;
    const auto validation=validationReplay_;
    const auto screenOff=phoneScreenOff_; const auto memoryTranslation=memoryTranslation_;
    if(!drawPreview&&!meshPreview){imageView_=0;resourceMode_=0;imageTab_=-1;imageTabRequest_=true;}
    if(validation)validationReport_={{"status","running"}};
    const auto overrides = revert ? std::map<uint64_t, std::filesystem::path>{} : activeOverrides_;
    const auto generation = selectionGeneration_;
    const auto execution = selectedExecution_;
    const auto meshInstance = meshInstance_;
    const auto shaderDirectory = session_ / "shaders";
    const auto documents=shaderDocuments_;
    const auto subdraw=selectedSubdraw_;
    const auto fullDrawReplay=fullDrawReplay_;
    const auto requestedDrawMode=drawVisualization_;
    if (drawPreview && execution >= 0 && !fresh && !revert && RestoreInspection(static_cast<size_t>(execution))) return;
    std::string inspectionKey;
    if (drawPreview && !validation && execution >= 0) try { inspectionKey = InspectionCacheKey(static_cast<size_t>(execution)); } catch (...) {}
    const bool reuseDraw=drawPreview&&!fresh&&!validation&&imageShownGeneration_==generation&&
        diagnosticExecution_==execution&&diagnosticSubdraw_==subdraw&&diagnosticResources_.count(0);
    const auto cachedDiagnostics=reuseDraw?diagnosticResources_:decltype(diagnosticResources_){};
    const auto cachedErrors=reuseDraw?diagnosticErrors_:decltype(diagnosticErrors_){};
    const auto cachedUvDetail=reuseDraw?uvDetail_:std::string{};
    const auto cachedIndirect=indirectParameters_;
    const auto frame = requestedFrame ? requestedFrame : dump && execution >= 0 ? capture->executions[execution].frame :
        frame_ > 0 ? static_cast<uint32_t>(frame_) : execution >= 0 ? capture->executions[execution].frame : 1u;
    if (dump && execution < 0) { status_ = "Select a submitted draw/dispatch occurrence before requesting its resources."; return; }
    Start(drawPreview ? "Fetching selected draw data" : dump ? "Replaying selected event resources" : "Rendering frame " + std::to_string(frame), [this, capture, tools, generation, execution, frame, dump, revert, mode, serial, optimize, validation, overrides, thumbnailOnly, meshInstance, shaderDirectory, meshPreview, drawPreview, descriptorImages,documents,screenOff,memoryTranslation,subdraw,fresh,fullDrawReplay,requestedDrawMode,reuseDraw,cachedDiagnostics,cachedErrors,cachedUvDetail,cachedIndirect,inspectionKey] {
        const auto queryStarted=std::chrono::steady_clock::now();
        WorkspaceResult r; r.selectionGeneration = generation;
        r.inspectionCacheKey = inspectionKey;
        r.replayResult = true;
        r.retryReplay=true;r.retryDump=dump;r.retryRevert=revert;
        r.replayFrame = frame;
        r.thumbnailOnly = thumbnailOnly;
        r.meshPreview = meshPreview;
        r.drawPreview = drawPreview;
        r.inspection=drawPreview;r.descriptorImages=descriptorImages||drawPreview;
        std::string shaderErrors;
        if(drawPreview){
            const auto& event=capture->events[capture->executions.at(execution).event];
            const auto stages=capture->pipelines.find(event.pipeline);
            if(stages!=capture->pipelines.end())for(const auto& stage:stages->second){
                if(cancel_.load())throw std::runtime_error("Draw inspection cancelled");
                try{
                    const auto existing=documents.find(ShaderKey(stage));
                    if(existing!=documents.end())r.stageDocuments.push_back(existing->second);
                    else{
                        auto document=std::make_shared<WorkspaceResult>(LoadShaderDocument(shaderDirectory/("sh"+std::to_string(stage.module)),stage,tools,&cancel_));
                        document->shaderEditLimitation=capture->ModuleEditLimitation(stage.module);r.stageDocuments.push_back(std::move(document));
                    }
                }catch(const std::exception& error){if(cancel_.load())throw;shaderErrors+=stage.stage+": "+error.what()+"\n";}
            }
        }
        r.overrides = overrides;
        auto run = NewSession(sessionsDir_);
        const auto target = ResolveReplayTarget(mode, capture->android, serial, tools.at("adb"), &cancel_);
        ReplayRequest request; request.capture = capture->source; request.output = run; request.frame = frame;
            request.memoryTranslation = memoryTranslation;
        request.progress=[](const std::string& text){LOGI("replay")<<text;};
        request.expectedCaptureHash = capture->fingerprint; request.selectionGeneration = generation;
        request.cacheDirectory = sessionsDir_.parent_path() / "replay-cache";
        request.optimize = optimize;
        request.outputsOnly = drawPreview; request.reuseArtifacts = !revert&&!fresh;
        request.descriptorImages=descriptorImages&&!drawPreview;request.drawInspection=drawPreview;request.validation=validation;request.screenOff=screenOff&&target.android;
        if(validation)request.timeout=std::chrono::seconds(600);
        request.overrides = overrides; request.prefix = overrides.empty() ? "baseline" : "modified";
        if (dump) request.dump = capture->DumpRequest(static_cast<size_t>(execution));
        if(drawPreview&&capture->events[capture->executions[execution].event].name.rfind("vkCmdDraw",0)==0){
            request.visualization="original";request.indirectSubdraw=subdraw;request.visualizationPipeline=capture->events[capture->executions[execution].event].pipeline;
            if(subdraw>=0){
                for(const auto& stage:capture->pipelines.at(request.visualizationPipeline)){
                    const auto file=overrides.count(stage.module)?overrides.at(stage.module):shaderDirectory/("sh"+std::to_string(stage.module));
                    if(ShaderUsesDrawIndex(file))throw std::runtime_error("Individual indirect draws using gl_DrawID are not supported yet. Select All draws.");
                }request.indirectDrawIdSafe=true;
            }
        }
        ReplayResult result;
        try{
#ifdef IMGUI_TEMPLATE_TESTS
            if(std::getenv("GFXRECON_GUI_TEST_LOCKED_REPLAY"))throw AndroidUnlockRequired(ParseAndroidLockState("KeyguardServiceDelegate\n showing=true\n secure=true","test-phone"));
#endif
            if(reuseDraw){
                result.resources=cachedDiagnostics.at(0);result.image=PrimaryOutputImage(result.resources);result.target=target.Label();result.timings=Json::object();
            }else result=ReplayCapture(request,target,tools,&cancel_);
        }catch(const AndroidUnlockRequired& error){r.failed=true;r.message=error.what();r.unlockRequired=error.state;return r;}
        catch(const std::exception& error){
            if((!validation&&!drawPreview)||cancel_.load())throw;
            if(validation){std::ifstream report(run/"validation.json");if(report)r.validationReport=Json::parse(report);
            else r.validationReport={{"status","failed"},{"message",error.what()}};}
            r.failed=true;r.message=error.what();return r;
        }
        for(auto& asset:result.resources)if(asset.metadata.contains("imageId"))EnrichImageMetadata(*capture,asset.metadata);
        r.replayImage = result.image; r.replayTarget = result.target;
        r.resources = result.resources;
        if(dump&&subdraw<0)r.indirectParameters=reuseDraw?cachedIndirect:ReadDrawParameters(run,capture->events[capture->executions[execution].event].block);
        r.validationReport=result.validationReport;
        if (dump) r.dumpBlock = capture->events.at(capture->executions.at(static_cast<size_t>(execution)).event).block;
        if (dump) r.dumpExecution = execution;
        if (dump&&!reuseDraw) {
            try {
                const auto& event = capture->events.at(capture->executions.at(static_cast<size_t>(execution)).event);
                const auto& stages = capture->pipelines.at(event.pipeline);
                const auto stage = std::find_if(stages.begin(), stages.end(), [](const auto& s) { return s.stage.find("VERTEX") != std::string::npos; });
                const auto binary = stage != stages.end() ? (overrides.count(stage->module) ? overrides.at(stage->module) : shaderDirectory / ("sh" + std::to_string(stage->module))) : std::filesystem::path{};
                r.mesh = std::make_shared<MeshData>(ReadMeshData(*capture, static_cast<size_t>(execution), run, binary, meshInstance, &cancel_));
                r.mesh->target = result.target;
                for(auto& record:r.mesh->records)if(record)record->target=result.target;
            } catch (const std::exception& error) { r.meshError = error.what(); LOGW("mesh") << error.what(); }
        }
        if(drawPreview&&request.visualizationPipeline){
            r.diagnosticResources=cachedDiagnostics;r.diagnosticErrors=cachedErrors;r.uvDetail=cachedUvDetail;
            r.diagnosticResources[0]=result.resources;
            std::filesystem::path uv;
            if((fullDrawReplay||requestedDrawMode==4)&&!r.diagnosticResources.count(4)&&!r.diagnosticErrors.count(4))try{
                const auto& stages=capture->pipelines.at(request.visualizationPipeline);
                const auto stage=std::find_if(stages.begin(),stages.end(),[](const auto& s){return s.stage.find("FRAGMENT")!=std::string::npos;});
                if(stage==stages.end())throw std::runtime_error("UV density unavailable: no fragment stage");
                if(!stage->specialization.is_null())throw std::runtime_error("UV density unavailable for specialized fragment interfaces");
                const auto binary=overrides.count(stage->module)?overrides.at(stage->module):shaderDirectory/("sh"+std::to_string(stage->module));
                const auto source=run/"uv-checker.frag";uv=run/"uv-checker.spv";
                {std::ofstream out(source);out<<UvCheckerboardSource(binary,stage->entry,r.uvDetail);}
                gfx::CompileShader(source,{0,"VK_SHADER_STAGE_FRAGMENT_BIT","main"},uv,tools,&cancel_);
            }catch(const std::exception& error){if(cancel_.load())throw;r.diagnosticErrors[4]=error.what();uv.clear();}
            const char* modes[]={"original","solid","wireframe","depth","uv","silhouette"};
            for(int diagnostic=1;diagnostic<=5;++diagnostic){
                if(cancel_.load())throw std::runtime_error("Draw diagnostic query cancelled");
                if(!fullDrawReplay&&diagnostic!=requestedDrawMode&&!(requestedDrawMode==5&&diagnostic==1))continue;
                if(r.diagnosticResources.count(diagnostic))continue;
                if(r.diagnosticErrors.count(diagnostic))continue;
                try{
                    for(const auto& stage:capture->pipelines.at(request.visualizationPipeline)){
                        const auto limitation=capture->ModuleEditLimitation(stage.module);
                        if(!limitation.empty())throw std::runtime_error("Draw visualization unavailable: "+limitation);
                    }
                    auto pass=request;pass.output=NewSession(sessionsDir_);pass.visualization=modes[diagnostic];
                    pass.outputsOnly=true;pass.drawInspection=false;pass.descriptorImages=false;
                    pass.uvShader=diagnostic==4?uv:std::filesystem::path{};
                    if(diagnostic==5){
                        auto color=[](const auto& assets){for(const auto& asset:assets)if(asset.metadata.value("category","")=="output"&&asset.metadata.value("aspect","")=="COLOR"&&asset.metadata.value("location",0u)==0&&asset.file.extension()==".bmp")return asset.file;return std::filesystem::path{};};
                        pass.outlineBaseImage=color(result.resources);
                        if(r.diagnosticResources.count(1))pass.outlineCoverageImage=color(r.diagnosticResources.at(1));
                    }
                    LOGI("replay")<<"Fetching draw diagnostic "<<modes[diagnostic];
                    const auto output=ReplayCapture(pass,target,tools,&cancel_);
                    auto& assets=r.diagnosticResources[diagnostic];
                    for(const auto& asset:result.resources)if(asset.metadata.value("category","")!="output")assets.push_back(asset);
                    for(const auto& asset:output.resources)if(asset.metadata.value("category","")=="output"&&asset.metadata.value("aspect","")=="COLOR")assets.push_back(asset);
                    const bool scalar=std::any_of(result.resources.begin(),result.resources.end(),[](const auto& asset){const auto aspect=asset.metadata.value("aspect","");return asset.metadata.value("category","")=="output"&&(aspect=="DEPTH"||aspect=="STENCIL");});
                    std::filesystem::path overlay;std::string overlayError;uint32_t overlayWidth=0,overlayHeight=0;
                    if(scalar)try{
                        auto color=[](const auto& resources)->const ResourceArtifact&{
                            for(const auto& asset:resources)if(asset.metadata.value("category","")=="output"&&asset.metadata.value("aspect","")=="COLOR"&&asset.metadata.value("location",0u)==0)return asset;
                            throw std::runtime_error("No readable COLOR 0 diagnostic for this render pass");
                        };
                        const auto display=color(output.resources);std::filesystem::path coverageA=display.file,coverageB;
                        if(diagnostic==5){
                            coverageA=color(r.diagnosticResources.at(1)).file;
                            for(const auto& asset:output.resources)if(asset.role=="Diagnostic coverage")coverageB=asset.file;
                        }else{
                            auto maskPass=pass;maskPass.output=NewSession(sessionsDir_);maskPass.coverageVariant=true;
                            if(diagnostic==4){
                                maskPass.visualization="solid";maskPass.uvShader.clear();
                                if(r.diagnosticResources.count(1)){
                                    coverageA=color(r.diagnosticResources.at(1)).file;
                                    for(const auto& asset:r.diagnosticResources.at(1))if(asset.role=="Coverage variant")coverageB=asset.file;
                                }else{
                                    auto solid=maskPass;solid.output=NewSession(sessionsDir_);solid.coverageVariant=false;
                                    coverageA=color(ReplayCapture(solid,target,tools,&cancel_).resources).file;
                                }
                            }
                            if(coverageB.empty()){
                                const auto alternate=ReplayCapture(maskPass,target,tools,&cancel_);coverageB=color(alternate.resources).file;
                            }
                        }
                        if(coverageA.empty()||coverageB.empty())throw std::runtime_error("Diagnostic coverage mask was not returned");
                        const auto rgba=MakeDrawOverlay(LoadImage(coverageA),LoadImage(coverageB),LoadImage(display.file),
                            SourceEncodingForImage(display.metadata.value("format",std::string{})),diagnostic==5,diagnostic==2?255:192);
                        overlay=pass.output/"scalar-overlay.png";WritePng(overlay,rgba);
                        overlayWidth=rgba.width;overlayHeight=rgba.height;
                        assets.push_back({overlay,std::filesystem::file_size(overlay),"Geometry overlay",{{"category","overlay"}}});
                        assets.push_back({coverageB,std::filesystem::file_size(coverageB),"Coverage variant",{{"category","coverage"}}});
                    }catch(const std::exception& error){if(cancel_.load())throw;overlayError=error.what();LOGW("replay")<<"Scalar overlay: "<<overlayError;}
                    // Diagnostic pipelines intentionally disable depth/stencil writes.
                    // Keep original scalar readbacks and attach a display-only annotation.
                    for(auto asset:result.resources)if(asset.metadata.value("category","")=="output"&&asset.metadata.value("aspect","")!="COLOR"){
                        if(!overlay.empty()){
                            const auto dimensions=asset.metadata.value("dimensions",asset.metadata.value("extent",Json::array()));
                            if(dimensions.is_array()&&dimensions.size()>=2&&dimensions[0]==overlayWidth&&dimensions[1]==overlayHeight)
                                asset.metadata["overlayFile"]=overlay.u8string();
                            else asset.metadata["overlayUnavailable"]="Attachment extent differs from the color diagnostic";
                        }else asset.metadata["overlayUnavailable"]=overlayError;
                        assets.push_back(std::move(asset));
                    }
                }catch(const AndroidUnlockRequired& error){r.failed=true;r.message=error.what();r.unlockRequired=error.state;return r;}
                catch(const std::exception& error){if(cancel_.load())throw;r.diagnosticErrors[diagnostic]=error.what();LOGW("replay")<<modes[diagnostic]<<": "<<error.what();}
            }
        }
        r.message = "Replay artifacts: " + run.u8string() + " (" + result.target + ")";
        const auto elapsed=r.diagnosticResources.empty()?result.timings.value("elapsed_seconds",0.0):std::chrono::duration<double>(std::chrono::steady_clock::now()-queryStarted).count();
        r.message += " | " + std::to_string(elapsed) + " s";
        if(!r.diagnosticResources.empty())r.message+=" | "+std::to_string(r.diagnosticResources.size())+" cached display modes";
        if (result.timings.value("artifact_cache_hit", false)) r.message += " | verified cached output";
        if(reuseDraw)r.message+=" | reused original draw data";
        if (result.timings.value("optimized_replay", false)) r.message += " | optimized replay copy";
        if (result.timings.value("optimizer_status", "").find("failed") == 0) r.message += " | optimizer failed; using original capture";
        if (result.timings.value("replay_update_required", false)) r.message += " | Install the bundled replay APK to enable pipeline-cache acceleration.";
        if(validation)r.message+=" | Vulkan validation: "+std::to_string(r.validationReport.value("errors",0))+" errors, "+std::to_string(r.validationReport.value("warnings",0))+" warnings";
        if(!shaderErrors.empty())r.message+=" | Shader data unavailable: "+shaderErrors;
        if(!r.meshError.empty())r.message+=" | Mesh: "+r.meshError;
        return r;
    }, dump ? JobKind::Dump : JobKind::Replay, frame);
    if(drawPreview&&Busy()){jobExecution_=execution;executionStatuses_[execution]={PanelState::Running,"Fetching pipeline, shaders, mesh and bound images"};}
}
void Workspace::ApplyCandidate() {
    if(capture_&&capture_->IsGlTrace()){EditGlShader(1);return;}
    imageView_=0;resourceMode_=0;imageTab_=-1;imageTabRequest_=true;
    if (!capture_ || capture_->source.extension() != ".gfxr" || !shader_.module || candidate_.empty() || candidateText_ != editor_.GetText()) {
        status_ = "Compile the current captured module before applying a replay override."; return;
    }
    const auto reason = capture_->ModuleEditLimitation(shader_.module);
    if (!reason.empty()) { status_ = reason; return; }
    const auto capture = capture_;
    const auto tools = tools_;
    const auto mode = replayMode_;
    const auto serial = androidSerial_;
    const auto optimize = optimizeReplay_;
    const auto generation = selectionGeneration_;
    const auto validation=validationReplay_;
    const auto screenOff=phoneScreenOff_; const auto memoryTranslation=memoryTranslation_;
    if(validation)validationReport_={{"status","running"}};
    auto overrides = activeOverrides_; overrides[shader_.module] = candidate_;
    const auto frame = frame_ > 0 ? static_cast<uint32_t>(frame_) : selectedExecution_ >= 0 ? capture->executions[selectedExecution_].frame : 1u;
    Start("Replaying baseline and modified shader", [this, capture, tools, generation, frame, overrides, mode, serial, optimize,validation,screenOff,memoryTranslation] {
        WorkspaceResult r; r.selectionGeneration = generation; r.replayResult = true; r.overrides = overrides; r.replayFrame = frame;
        const auto run = NewSession(sessionsDir_);
        const auto target = ResolveReplayTarget(mode, capture->android, serial, tools.at("adb"), &cancel_);
        r.replayTarget = target.Label();
        for (auto name : {"baseline", "modified"}) {
            auto dir = run / name; std::filesystem::create_directories(dir);
            ReplayRequest request; request.capture = capture->source; request.output = dir; request.frame = frame; request.prefix = name;
            request.memoryTranslation = memoryTranslation;
            request.expectedCaptureHash = capture->fingerprint; request.selectionGeneration = generation;
            request.cacheDirectory = sessionsDir_.parent_path() / "replay-cache";
            request.optimize = optimize;
            request.validation=validation;request.screenOff=screenOff&&target.android;
            if(validation)request.timeout=std::chrono::seconds(600);
            request.reuseArtifacts = false;
            if (std::string(name) == "modified") request.overrides = overrides;
            const auto result = ReplayCapture(request, target, tools, &cancel_);
            if(validation){
                if(r.validationReport.is_null())r.validationReport={{"status","complete"},{"enabled",true},{"errors",0},{"warnings",0},{"messages",Json::array()}};
                for(const auto key:{"errors","warnings"})r.validationReport[key]=r.validationReport[key].get<int>()+result.validationReport.value(key,0);
                for(auto message:result.validationReport.value("messages",Json::array())){message["message"]="["+std::string(name)+"] "+message.value("message",std::string{});r.validationReport["messages"].push_back(message);}
            }
            (std::string(name) == "baseline" ? r.replayImage : r.modifiedImage) = result.image;
        }
        AtomicJson(run / "manifest.json", Json{{"owner", "gfxrecon_gui"}, {"schema", 2}, {"complete", true},
            {"capture_sha256", capture->fingerprint}, {"selection_generation", generation}, {"source", capture->source.u8string()},
            {"target", target.Label()}, {"frame", frame}, {"override_count", overrides.size()},
            {"baseline", r.replayImage.u8string()}, {"modified", r.modifiedImage.u8string()},
            {"baseline_manifest_sha256", Sha256File(run / "baseline/manifest.json", &cancel_)},
            {"modified_manifest_sha256", Sha256File(run / "modified/manifest.json", &cancel_)}});
        r.message = "Baseline/modified replay complete. Revert and render baseline to remove overrides. Artifacts: " + run.u8string();
        return r;
    }, JobKind::Replay, frame);
}
void Workspace::DrawShader() {
    if (inspection_) { DrawGlesLiveShaders(); return; }
    const bool gles=capture_&&capture_->IsGlTrace();const bool glesCurrent=gles&&PrepareGlesShaderDocument();
    const bool androidGles=capture_&&capture_->IsGles();
    auto glesDocument=glesShaderDocuments_.find(glesShaderDocumentKey_);
    bool glesEditable=glesCurrent&&glesDocument!=glesShaderDocuments_.end()&&!glesDocument->second.original.empty()&&shaderEditLimitation_.empty();
    if (focusShader_) { ImGui::SetNextWindowFocus(); focusShader_ = false; }
    const bool visible = ImGui::Begin("Shader");
    if (!visible) { ImGui::End(); return; }
    if (capture_ && capture_->IsD3D12()) {
        ImGui::TextWrapped("%s", capture_->ModuleEditLimitation(0).c_str());
        if (!shaderMetadata_.empty() && shaderEditLimitation_ == capture_->ModuleEditLimitation(0)) {
            const auto metadata=Json::parse(shaderMetadata_,nullptr,false);
            if(metadata.is_object()){
                ImGui::Text("PSO %llu | %s",static_cast<unsigned long long>(metadata.value("pipeline_state",uint64_t{0})),metadata.value("stage","").c_str());
                if(metadata.contains("unavailable"))ImGui::TextWrapped("%s",metadata.value("unavailable","").c_str());
                else{
                    ImGui::Text("%llu bytes | %s",static_cast<unsigned long long>(metadata.value("bytes",uint64_t{0})),metadata.value("container","").c_str());
                    ImGui::TextWrapped("SHA-256: %s",metadata.value("sha256","").c_str());
                    ImGui::SeparatorText("Captured bytes (first 512 bytes)");
                    ImGui::TextUnformatted(assembly_.c_str());
                }
            }
        }
        else ImGui::TextDisabled("Select a stage in Pipeline to inspect captured bytecode.");
        ImGui::End();
        return;
    }
    if (glsl_.empty() && assembly_.empty() && shaderMetadata_.empty()) {
        { RefreshOverlay refresh(Refreshing("Shader"));
        ImGui::TextWrapped("%s",selectedExecution_>=0&&ExecutionState(selectedExecution_)==PanelState::Running?"Fetching selected draw shaders...":"Select a shader stage or open a .spv / GLSL / .spvasm file."); }
        ImGui::End(); return;
    }
    { RefreshOverlay refresh(Refreshing("Shader"));
    std::vector<ShaderStage> choices;
    if(glesCurrent){for(const auto& stage:glesState_.at("program").at("stages"))choices.push_back({0,stage.value("stage",std::string{}),"main"});}
    else if(!gles&&capture_&&selectedEvent_<capture_->events.size()){
        const auto stages=capture_->pipelines.find(capture_->events[selectedEvent_].pipeline);if(stages!=capture_->pipelines.end())choices=stages->second;
    }
    if(!choices.empty()){
        ImGui::SetNextItemWidth(200);const auto current=inspection::StageName(shader_.stage);
        bool changedStage=false;
        if(ImGui::BeginCombo("##shader-stage",current.c_str())){
            for(const auto& stage:choices){const auto label=inspection::StageName(stage.stage);if(ImGui::Selectable(label.c_str(),label==current)){LoadShader(stage);changedStage=true;}}ImGui::EndCombo();
        }
        if(gles&&changedStage){PrepareGlesShaderDocument();glesDocument=glesShaderDocuments_.find(glesShaderDocumentKey_);glesEditable=glesDocument!=glesShaderDocuments_.end()&&!glesDocument->second.original.empty()&&shaderEditLimitation_.empty();}
        ImGui::SameLine();if(gles)ImGui::TextDisabled("%s | %s",glesShaderObjectLabel_.c_str(),shader_.entry.c_str());else ImGui::TextDisabled("Module %llu | %s",shader_.module,shader_.entry.c_str());
    }
    const char* formats[] = {gles?glesShaderAssociatedSource_?"Associated GLSL":"Captured GLSL":"Reconstructed GLSL", gles?"Program interface":"SPIR-V assembly", gles&&glesShaderAssociatedSource_?"Application source":"Captured source", gles?"Program / binary provenance":"Debug metadata"};
    int next = representation_;
    ImGui::SetNextItemWidth(-1);
    if (ImGui::Combo("##representation", &next, formats, 4)) {
        // Edits are saved after Render below. GetText adds a final newline,
        // so serializing an untouched view here would create unsaved edits.
        representation_ = next;
        editor_.SetLanguageDefinition(next==0||next==2?GlslLanguage():SpirvLanguage());
        editor_.SetText(next == 0 ? glsl_ : next == 1 ? assembly_ : next == 2 ? capturedSource_ : shaderMetadata_);
        if (next >= 2||(gles&&next==1)) { readOnly_ = true; editor_.SetReadOnly(true); }
        resetShaderScroll_ = true;
    }
    ImGui::SetItemTooltip("%s",gles?"Captured GLSL is original application source when retained or verified against its binary. Program interface and binary provenance are separate views.":"Shader representation. GLSL is reconstructed from captured SPIR-V; captured source/debug metadata are separate views.");
    if(gles&&representation_==0&&glsl_.empty())ImGui::TextWrapped("%s",shaderEditLimitation_.c_str());
    const bool editableRepresentation=gles?representation_==0&&glesEditable:representation_<2;
    if(androidGles&&glesCurrent&&!glesEditable&&glesDocument!=glesShaderDocuments_.end()&&glesDocument->second.original.empty()&&capturedSource_.empty()){
        ImGui::TextWrapped("Import a shader source companion for this trace to inspect its GLSL.");
        ImGui::BeginDisabled(Busy()||CaptureSessionActive());if(ImGui::Button("Import shader sources"))LoadGlesApplicationSources();ImGui::EndDisabled();
    }
    bool toolbarChanged=false;
    bool editing = !readOnly_;
    ImGui::BeginDisabled(!editableRepresentation);
    if (ImGui::Checkbox("Edit", &editing)) {
        readOnly_ = !editing;
        editor_.SetReadOnly(readOnly_);
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("More")) ImGui::OpenPopup("shader-actions");
    if (ImGui::BeginPopup("shader-actions")) {
    if (ImGui::Button("Copy")) ImGui::SetClipboardText(editor_.GetText().c_str());
    ImGui::SameLine();
    if (ImGui::Button("Export")) {
        try {
            const auto ext = representation_ == 0 ? "glsl" : representation_ == 1 ? gles?"json":"spvasm" : representation_ == 2 ? "txt" : "json";
            if (const auto path = tpl::SaveFileDialog("Shader text", ext, ("shader." + std::string(ext)).c_str())) {
                const auto destination = std::filesystem::u8path(*path);
                if (std::filesystem::weakly_canonical(destination) == std::filesystem::weakly_canonical(std::filesystem::u8path(shaderPath_)) ||
                    (capture_ && std::filesystem::weakly_canonical(destination) == std::filesystem::weakly_canonical(capture_->source)))
                    throw std::runtime_error("Choose a separate export file to preserve the original capture and shader binary");
                WriteText(destination, editor_.GetText());
                if (representation_ == 0) {exportedGlsl_ = editor_.GetText();if(gles&&glesDocument!=glesShaderDocuments_.end())glesDocument->second.exported=exportedGlsl_;}
                if (representation_ == 1) exportedAssembly_ = editor_.GetText();
                status_ = "Shader text exported: " + *path;
            }
        } catch (const std::exception& error) { status_ = error.what(); }
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(gles || shaderPath_.empty() || (!shader_.module && std::filesystem::u8path(shaderPath_).extension() != ".spv"));
    if (ImGui::Button("Export binary")) {
        try {
            if (const auto path = tpl::SaveFileDialog("Captured SPIR-V", "spv", "captured.spv")) {
                const auto destination = std::filesystem::u8path(*path), original = std::filesystem::u8path(shaderPath_);
                if (std::filesystem::weakly_canonical(destination) == std::filesystem::weakly_canonical(original) ||
                    (capture_ && std::filesystem::weakly_canonical(destination) == std::filesystem::weakly_canonical(capture_->source)))
                    throw std::runtime_error("Choose a separate export file");
                std::filesystem::copy_file(original, destination, std::filesystem::copy_options::overwrite_existing);
                status_ = "Exact captured binary exported: " + *path;
            }
        } catch (const std::exception& error) { status_ = error.what(); }
    }
    ImGui::EndDisabled(); ImGui::SameLine();
    if (ImGui::Button("Revert text")) {
        glsl_ = originalGlsl_; assembly_ = originalAssembly_;
        if(gles&&glesDocument!=glesShaderDocuments_.end())glesDocument->second.text=glesDocument->second.original;
        editor_.SetText(representation_ == 0 ? glsl_ : representation_ == 1 ? assembly_ : representation_ == 2 ? capturedSource_ : shaderMetadata_); dirty_ = false;
        resetShaderScroll_ = true;
    }
    ImGui::SameLine();
    if (ImGui::Button("Top")) resetShaderScroll_ = true;
    ImGui::EndPopup();
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(Busy()||!editor_.CanUndo());
    if(ImGui::Button("Undo")){editor_.Undo();toolbarChanged=true;}
    ImGui::EndDisabled();
    if(ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))ImGui::SetTooltip("Undo text edit (%s+Z).\nReplay changes only after Compile and Apply.",ImGui::GetIO().ConfigMacOSXBehaviors?"Cmd":"Ctrl");
    ImGui::SameLine();
    ImGui::BeginDisabled(Busy()||!editor_.CanRedo());
    if(ImGui::Button("Redo")){editor_.Redo();toolbarChanged=true;}
    ImGui::EndDisabled();
    if(ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))ImGui::SetTooltip("Redo text edit (%s).\nReplay changes only after Compile and Apply.",ImGui::GetIO().ConfigMacOSXBehaviors?"Cmd+Shift+Z":"Ctrl+Y");
    ImGui::SameLine();
    ImGui::BeginDisabled(Busy()||CaptureSessionActive()||(gles? !glesEditable || (glesDocument->second.applied.empty()&&glesDocument->second.compiled.empty()&&!dirty_):(readOnly_&&!dirty_&&candidate_.empty()&&!activeOverrides_.count(shader_.module))));
    if(ImGui::Button("Reset shader"))ResetShader();
    ImGui::EndDisabled();
    if(ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))ImGui::SetTooltip("Restore the captured shader, clear text history and the candidate, and replay automatically.\nOther shader overrides are retained.");
    ImGui::SameLine();
    ImGui::BeginDisabled((Busy() && !autoReplayRunning_) || readOnly_ || !editableRepresentation || !shaderEditLimitation_.empty() || (!gles&&(!ToolAvailable(representation_ == 1 ? "assembler" : "compiler") || !ToolAvailable("validator"))));
    if (ImGui::Button("Compile")) CompileShader();
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("Compile and validate the current shader candidate. %s", shaderEditLimitation_.c_str());
    ImGui::SameLine();
    ImGui::BeginDisabled((Busy() && !autoReplayRunning_) || (gles? !glesEditable || glesDocument->second.compiled.empty() || glesDocument->second.compiled!=editor_.GetText() : !shader_.module || !shaderEditLimitation_.empty() || candidate_.empty() || candidateText_ != editor_.GetText()));
    if (ImGui::Button("Apply")) ApplyCandidate();
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("%s", gles ? "Apply the validated GLSL to replay the selected draw." :
        "Apply the validated candidate to fresh replay and compare against a matching baseline.");
    ImGui::SetNextItemWidth(-ImGui::CalcTextSize("Find next").x - 28);
    ImGui::InputTextWithHint("##shader-search", "Find...", &shaderSearch_);
    ImGui::SameLine();
    if (ImGui::Button("Find next") && !shaderSearch_.empty()) {
        const auto lines = editor_.GetTextLines();
        const auto start = editor_.GetCursorPosition();
        for (size_t n = 0; n < lines.size(); ++n) {
            const size_t row = (static_cast<size_t>(start.mLine) + n) % lines.size();
            const auto pos = lines[row].find(shaderSearch_, n == 0 ? static_cast<size_t>(start.mColumn + 1) : 0);
            if (pos != std::string::npos) {
                editor_.SetCursorPosition({static_cast<int>(row), static_cast<int>(pos)});
                editor_.SetSelection({static_cast<int>(row), static_cast<int>(pos)}, {static_cast<int>(row), static_cast<int>(pos + shaderSearch_.size())});
                break;
            }
        }
    }
    const bool uses = capture_&&(glesCurrent||shader_.module);
    const float referencesHeight = uses ? std::min(150.0f, ImGui::GetContentRegionAvail().y * .25f) : 0;
    const float editorHeight = std::max(60.0f, ImGui::GetContentRegionAvail().y - ImGui::GetTextLineHeightWithSpacing() - referencesHeight);
    if (editorFont_) ImGui::PushFont(editorFont_);
    if (resetShaderScroll_) {
        editor_.SetCursorPosition({0, 0});
        editor_.SetSelection({0, 0}, {0, 0});
        ImGui::SetNextWindowScroll(ImVec2(0, 0));
        resetShaderScroll_ = false;
    }
    editor_.SetHandleKeyboardInputs(!Refreshing("Shader"));editor_.SetHandleMouseInputs(!Refreshing("Shader"));
    editor_.SetReadOnly(readOnly_||Refreshing("Shader")||(gles&&!editableRepresentation));
    editor_.Render("source-editor", ImVec2(0, editorHeight));
    editor_.SetReadOnly(readOnly_);
    if (editorFont_) ImGui::PopFont();
    if ((editor_.IsTextChanged()||toolbarChanged) && editableRepresentation && (!gles||!readOnly_)) {
        (representation_ ? assembly_ : glsl_) = editor_.GetText();
        dirty_ = glsl_ != originalGlsl_ || (!gles&&assembly_ != originalAssembly_);
    }
    if(glesDocument!=glesShaderDocuments_.end()&&gles){glesDocument->second.readOnly=readOnly_;if(representation_==0&&!readOnly_&&(editor_.IsTextChanged()||toolbarChanged))glesDocument->second.text=editor_.GetText();}
    if (uses) {
        ImGui::BeginChild("pipeline-uses", ImVec2(0, referencesHeight), ImGuiChildFlags_Borders | ImGuiChildFlags_ResizeY);
        ImGui::TextDisabled("Pipelines");
        if (ImGui::BeginTable("references", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable)) {
            ImGui::TableSetupColumn("Pipeline"); ImGui::TableSetupColumn("Entry"); ImGui::TableHeadersRow();
            struct Reference {uint64_t object;ShaderStage stage;};std::vector<Reference> references;
            if(gles){const auto& program=glesState_.at("program");references.push_back({program.value("binding_kind",std::string{})=="program_pipeline"?program.value("trace_pipeline",uint64_t{0}):program.value("trace_program",uint64_t{0}),{0,glesShaderStage_,"main"}});}
            else for(const auto& [pipeline,stages]:capture_->pipelines)for(const auto& stage:stages)if(stage.module==shader_.module)references.push_back({pipeline,stage});
            for(const auto& reference:references){const auto pipeline=reference.object;const auto& stage=reference.stage;
                ImGui::TableNextRow();ImGui::TableNextColumn();ImGui::PushID(stage.stage.c_str());
                const auto selectedPipeline=inspectedPipeline_?inspectedPipeline_:capture_->events[selectedEvent_].pipeline;
                if(ImGui::Selectable(std::to_string(pipeline).c_str(),gles||selectedPipeline==pipeline)){if(gles)focusPipeline_=true;else JumpToPipeline(pipeline);}
                ImGui::SetItemTooltip("%s | %s",stage.stage.c_str(),gles?"Shader edits affect the selected native draw":"Replacement affects every use of this module");
                ImGui::PopID();ImGui::TableNextColumn();ImGui::TextUnformatted(stage.entry.c_str());
            }
            ImGui::EndTable();
        }
        ImGui::EndChild();
    }
    if(gles)ImGui::TextDisabled("%s | %s | %s | %s",glesShaderObjectLabel_.c_str(),glesShaderStage_.c_str(),dirty_?"Modified":"Original",readOnly_?"Read only":"Editing");
    else ImGui::TextDisabled("Module %llu  |  %s  |  %s", shader_.module, dirty_ ? "Modified" : "Original", readOnly_ ? "Read only" : "Editing");
    ImGui::SetItemTooltip("%s\n%s\n%s", shaderPath_.c_str(), shaderEditLimitation_.empty() ? gles?"Original application GLSL or a verified source association; edits affect the selected draw":"GLSL is generated by SPIRV-Cross. Changes affect all module uses." : shaderEditLimitation_.c_str(),
        capture_ && shaderSelectionGeneration_ != selectionGeneration_ ? "Document retained from a previous selection." : "Document matches the current selection.");
    }
    ImGui::End();
}
void Workspace::RefreshDevices() {
    const auto adb = tools_["adb"];
    Start("Discovering Android devices", [this, adb] {
        WorkspaceResult r; r.devices = QueryAndroidDevices(adb, &cancel_); r.devicesUpdated = true;
        r.message = "Device discovery complete."; return r;
    });
}
std::string Workspace::ReplayDeviceLabel() const {
    if(capture_ && capture_->IsD3D12()) return "Local Windows (Direct3D 12)";
    if(capture_ && capture_->IsDesktopGl()) return "Local OpenGL";
    if(replayMode_==ReplayMode::Local)return LocalReplayLabel();
    const bool android = replayMode_ == ReplayMode::Android || (capture_ && (capture_->IsGles() || capture_->android));
    std::string selected=LocalReplayLabel();
    if(android){
        auto serial=androidSerial_;
        if(serial.empty()){
            for(const auto& device:devices_)if(device.state=="device"){
                if(!serial.empty()){serial.clear();break;}serial=device.serial;
            }
        }
        selected=serial.empty()?"Android (automatic phone)":"Android "+serial;
    }
    return replayMode_==ReplayMode::Automatic?"Automatic — "+selected:selected;
}
void Workspace::SetReplayDevice(ReplayMode mode,const std::string& serial){
    if(Busy()||(mode==replayMode_&&serial==androidSerial_))return;
    const bool serialChanged=androidSerial_!=serial;
    SetReplayMode(mode);androidSerial_=serial;
    if(serialChanged){InvalidateDrawResources();++selectionGeneration_;}
    ClearReplayViews();
    status_="Replay device: "+ReplayDeviceLabel();
    try{SaveConfiguration();}catch(const std::exception& error){LOGE("settings")<<error.what();}
}
void Workspace::ClearReplayViews(){
    mesh_.Release();meshGeneration_=meshRequestGeneration_=0;
    // Keep displayed pixels until a replay on the new target succeeds. They are
    // historical images; cached resource/draw identities were already invalidated.
    frameStatuses_.clear();failedFrames_.clear();thumbnailQueue_.clear();
    pendingDraw_=false;pendingFrame_=0;
    perfCapabilities_=Json();perfResult_=Json();perfPlotCache_.clear();
    validationReport_=Json();perfValidationError_.clear();
}
void Workspace::DrawReplaySettings(){
    if (capture_ && capture_->IsD3D12()) {
        ImGui::TextDisabled("Vulkan optimization and Android replay options do not apply to D3D12.");
        ImGui::BeginDisabled(Busy()||CaptureSessionActive());
        ImGui::Checkbox("Direct3D debug validation",&d3d12ValidationReplay_);
        ImGui::EndDisabled();
        return;
    }
    ImGui::BeginDisabled(Busy()||CaptureSessionActive());
    bool changed=ImGui::Checkbox("Optimize replay copy",&optimizeReplay_);
    ImGui::SetItemTooltip("Remove unused initialization and pipelines in a cached replay copy. Original capture and inspection data are preserved.");
    changed|=ImGui::Checkbox("Vulkan validation",&validationReplay_);
    ImGui::SetItemTooltip("Replay original API calls with VK_LAYER_KHRONOS_validation. Runs fresh, without optimized captures or result/pipeline caches.");
    changed|=ImGui::Checkbox("Phone screen off while replaying",&phoneScreenOff_);
    ImGui::SetItemTooltip("During Android replay, keep the physical panel off and restore its prior state afterward. Requires supported display-power controls.");
    ImGui::EndDisabled();
    if(changed){
        ++selectionGeneration_;InvalidateDrawResources();ClearReplayViews();
        status_="Replay options changed. Render again to apply them.";
        try{SaveConfiguration();}catch(const std::exception& error){LOGE("settings")<<error.what();}
    }
}
GlesReplayOptions Workspace::GlesReplaySettings() const {GlesReplayOptions options;options.programCache=glesProgramCache_;options.compilerWorkers=unsigned(glesCompilerWorkers_);options.timeout=std::chrono::seconds(600);if(const auto tool=tools_.find("artifact_transport");tool!=tools_.end())options.artifactTransport=std::filesystem::u8path(tool->second);return options;}
void Workspace::DrawReplayDeviceDialog(){
    if(openReplayDevice_){
        ImGui::OpenPopup("Replay device");openReplayDevice_=false;
        if(!Busy()&&!(capture_&&capture_->IsD3D12())&&ToolAvailable("adb"))RefreshDevices();
    }
    const auto* viewport=ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->GetCenter(),ImGuiCond_Appearing,ImVec2(.5f,.5f));
    const float width=std::min(ImGui::GetFontSize()*34,viewport->WorkSize.x*.94f);
    ImGui::SetNextWindowSize(ImVec2(width,0),ImGuiCond_Appearing);
    ImGui::SetNextWindowSizeConstraints(ImVec2(width,0),ImVec2(width,viewport->WorkSize.y*.9f));
    bool open=true;
    if(!ImGui::BeginPopupModal("Replay device",&open,ImGuiWindowFlags_NoDocking|ImGuiWindowFlags_AlwaysAutoResize|ImGuiWindowFlags_NoSavedSettings))return;
    ImGui::TextWrapped("Selected: %s",ReplayDeviceLabel().c_str());
    if (capture_ && capture_->IsD3D12()) {
        ImGui::TextWrapped("D3D12 captures replay on the local Windows host. Android replay is unavailable.");
        if (ImGui::Button("Close")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }
    ImGui::Separator();
    ImGui::BeginDisabled(Busy()||CaptureSessionActive());
    if(ImGui::Selectable("Automatic (based on capture)",replayMode_==ReplayMode::Automatic,ImGuiSelectableFlags_NoAutoClosePopups))SetReplayDevice(ReplayMode::Automatic,androidSerial_);
    if(ImGui::Selectable(LocalReplayLabel(),replayMode_==ReplayMode::Local,ImGuiSelectableFlags_NoAutoClosePopups))SetReplayDevice(ReplayMode::Local,androidSerial_);
    if(ImGui::Selectable("Android (single authorized phone)",replayMode_==ReplayMode::Android&&androidSerial_.empty(),ImGuiSelectableFlags_NoAutoClosePopups))SetReplayDevice(ReplayMode::Android,{});
    ImGui::SeparatorText("Android devices");
    bool selectedListed=androidSerial_.empty();
    for(const auto& device:devices_){
        selectedListed|=device.serial==androidSerial_;
        const auto label=device.serial+" ("+device.state+")";
        ImGui::BeginDisabled(device.state!="device");
        if(ImGui::Selectable(label.c_str(),replayMode_!=ReplayMode::Local&&androidSerial_==device.serial,ImGuiSelectableFlags_NoAutoClosePopups))SetReplayDevice(ReplayMode::Android,device.serial);
        ImGui::EndDisabled();ImGui::SetItemTooltip("%s",device.details.c_str());
    }
    if(!selectedListed)ImGui::TextDisabled("%s (not connected)",androidSerial_.c_str());
    ImGui::EndDisabled();
    if(capture_&&capture_->IsGles()&&replayMode_!=ReplayMode::Local){
        ImGui::SeparatorText("OpenGL ES programs");ImGui::BeginDisabled(Busy()||CaptureSessionActive());
        ImGui::Checkbox("Prepare and reuse program binaries",&glesProgramCache_);
        ImGui::SetItemTooltip("On first open, warm source-backed programs before rendering. Original GLSL remains available.");
        ImGui::BeginDisabled(!glesProgramCache_);int workers=glesCompilerWorkers_==4?0:1;
        if(ImGui::Combo("Compiler processes",&workers,"4 processes\0" "8 processes\0"))glesCompilerWorkers_=workers==0?4:8;
        ImGui::EndDisabled();ImGui::SetItemTooltip("Eight processes shorten the first warm-up; four use less memory. Prepared binaries are reused for later draws and reopening.");ImGui::EndDisabled();
    }
    if(devices_.empty())ImGui::TextWrapped("No Android devices listed. Connect and authorize a phone, then refresh.");
    ImGui::BeginDisabled(Busy()||!ToolAvailable("adb"));
    if(ImGui::Button("Refresh Android devices"))RefreshDevices();
    ImGui::EndDisabled();
    if(!ToolAvailable("adb"))ImGui::TextWrapped("Configure ADB in Settings > Tools and devices to discover phones.");
    if(Busy())ImGui::TextDisabled("%s",jobName_.c_str());
    ImGui::Separator();
    if(ImGui::Button("Close")||(ImGui::IsKeyPressed(ImGuiKey_Escape)&&ImGui::GetTopMostPopupModal()==ImGui::GetCurrentWindow()))ImGui::CloseCurrentPopup();
    if(ProblemDialogRequested())OpenProblemDialog();
    DrawProblemDialog();
    ImGui::EndPopup();
}
void Workspace::DrawToolSettings() {
    DrawCaptureEnvironment();
#ifdef __APPLE__
    ImGui::TextWrapped("Local replay on this Mac needs a Vulkan runtime. Install the LunarG Vulkan SDK (loader and MoltenVK), configure the host tools, and launch with the SDK environment. Offline inspection does not require the local Vulkan runtime.");
    ImGui::TextLinkOpenURL("Download Vulkan SDK for macOS", "https://vulkan.lunarg.com/sdk/home#mac");
    ImGui::Separator();
#endif
    if (ImGui::CollapsingHeader("Available operations", ImGuiTreeNodeFlags_DefaultOpen)) {
        auto operation = [&](const char* label, bool ready, const char* dependency) {
            ImGui::Text("%s: %s", label, ready ? "Available" : "Unavailable");
            if (!ready) { ImGui::SameLine(); ImGui::TextDisabled("Requires %s", dependency); }
        };
        operation("Offline JSONL navigation", true, "");
        operation("GFXR import", ToolAvailable("convert"), "gfxrecon-convert");
        operation("Captured shader extraction", ToolAvailable("extract"), "gfxrecon-extract");
        operation("GLSL reconstruction / reflection", true, "");
        operation("SPIR-V assembly view", ToolAvailable("disassembler"), "spirv-dis");
        operation("GLSL editing", ToolAvailable("compiler") && ToolAvailable("validator"), "glslangValidator and spirv-val");
        operation("SPIR-V assembly editing", ToolAvailable("assembler") && ToolAvailable("validator"), "spirv-as and spirv-val");
        operation("Local replay", ToolAvailable("replay"), "gfxrecon-replay");
        operation("Android setup / replay", ToolAvailable("adb"), "ADB and a compatible installed replay APK");
        ImGui::TextWrapped("Android capture/replay requires SDK Platform-Tools (adb), an authorized Vulkan device, and our compatible debug replay/layer APK. NDK and JDK are only needed when building the APKs.");
    }
    if(captureFocusTools_){ImGui::SetNextItemOpen(true);captureFocusTools_=false;}
    if (ImGui::CollapsingHeader("Tool configuration")) {
        ImGui::BeginDisabled(Busy());
        const float labels=ImGui::CalcTextSize("gpu_counter_producer").x+ImGui::CalcTextSize("Missing").x+ImGui::GetStyle().ItemSpacing.x*3;
        for (auto& [name, path] : tools_) {
            ImGui::SetNextItemWidth(std::max(100.0f,ImGui::GetContentRegionAvail().x-labels));
            if (ImGui::InputText(name.c_str(), &path)) { RefreshToolAvailability(); versions_.erase(name); }
            ImGui::SameLine(); ImGui::TextDisabled("%s", ToolAvailable(name) ? "Found" : "Missing");
            auto it = versions_.find(name);
            if (it != versions_.end()) ImGui::TextWrapped("%s", it->second.c_str());
        }
        ImGui::EndDisabled();
        if (ImGui::Button("Save tool paths")) {
            try { SaveConfiguration(); status_ = "Tool paths saved."; }
            catch (const std::exception& e) { status_ = e.what(); }
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(Busy());
        if (ImGui::Button("Check versions")) ProbeTools();
        ImGui::EndDisabled();
    }
    for(const auto& path:displayRecoveries_){
        ImGui::PushID(path.u8string().c_str());ImGui::TextWrapped("Replay display needs recovery: %s",path.parent_path().filename().u8string().c_str());
        ImGui::BeginDisabled(Busy());
        if(ImGui::Button("Restore phone display")){
            const auto tools=tools_;Start("Restoring replay display",[this,path,tools]{
                const auto journal=Json::parse(ReadText(path));const auto serial=journal.at("serial").get<std::string>();
                ResolveReplayTarget(ReplayMode::Android,true,serial,tools.at("adb"),&cancel_);
                RestoreAndroidReplayDisplay({tools.at("adb"),serial,&cancel_},path);WorkspaceResult r;r.message="Phone display restored on "+serial;return r;
            });
        }ImGui::EndDisabled();ImGui::PopID();
    }
    for (const auto& path : recoveries_) {
        ImGui::PushID(path.u8string().c_str());
        ImGui::TextWrapped("Capture settings need recovery: %s", path.parent_path().filename().u8string().c_str());
        ImGui::BeginDisabled(Busy());
        if (ImGui::Button("Restore device settings")) {
            const auto tools = tools_;
            Start("Restoring device capture settings", [this, path, tools] {
                const auto journal = Json::parse(ReadText(path));
                const auto serial = journal.at("serial").get<std::string>();
                ResolveReplayTarget(ReplayMode::Android, true, serial, tools.at("adb"), &cancel_);
                if (journal.value("schema", 0) == kGlesJournalSchema)
                    RestoreGlesJournal({tools.at("adb"), serial, &cancel_}, path);
                else
                    RestoreAndroidCapture({tools.at("adb"), serial, &cancel_}, path);
                WorkspaceResult r; r.message = "Capture settings restored on " + serial; return r;
            });
        }
        ImGui::EndDisabled(); ImGui::PopID();
    }
}
} // namespace gfx
