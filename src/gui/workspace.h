#pragma once

#include "analysis/capture.h"
#include "analysis/performance_series.h"
#include "gui/image_viewer.h"
#include "platform/android_display.h"
#include "gui/mesh_viewer.h"
#include "replay/replay.h"
#include "capture/capture.h"
#include "capture/gles_capture.h"
#include "capture/gles_live_worker.h"
#include "capture/gles_live_stream.h"
#include "capture/gles_live_thumbnail.h"
#include "core/image_io.h"
#include "capture/d3d12_session.h"
#include "capture/live_capture.h"
#include "capture/save_capture.h"
#include <TextEditor.h>
#include <atomic>
#include <future>
#include <functional>
#include <map>
#include <optional>
#include <mutex>
#include <set>
#include <list>
#include <deque>

namespace gfx {
// Defined in capture/gles_live_scene_scope.h, which the live workspace sources include.
struct GlesLiveObservedTarget;
struct GlesReplayOptions;
struct GlesReplayResult;
enum class PanelState { Inactive, Running, Success, Failed, Warning };
enum class JobKind { Import, Shader, Compile, Replay, Dump, Resource, Capture, Tools, Perf };
struct PanelStatus { PanelState state = PanelState::Inactive; std::string detail; };
struct WorkspaceResult {
    std::string inspectionCacheKey;
    bool perfOperation = false, perfProbe = false;
    Json perfData;
    std::shared_ptr<Capture> capture;
    std::filesystem::path session;
    std::map<std::string, std::string> versions;
    std::string text;
    std::string assembly;
    std::string reflection;
    std::string capturedSource, shaderMetadata;
    std::string shaderEditLimitation;
    std::string message;
    bool shader = false;
    ShaderStage shaderInfo;
    std::string shaderPath;
    std::filesystem::path replayImage;
    uint64_t selectionGeneration = 0;
    uint64_t imageViewGeneration = 0;
    std::filesystem::path candidate;
    std::string candidateText;
    std::filesystem::path modifiedImage;
    std::map<uint64_t, std::filesystem::path> overrides;
    bool replayResult = false;
    bool thumbnailOnly = false;
    bool meshPreview = false;
    bool drawPreview = false;
    bool depthPreview = false;
    bool descriptorImages = false;
    bool inspection = false;
    std::vector<std::shared_ptr<WorkspaceResult>> stageDocuments;
    Json validationReport;
    Json glesState;
    int glesMode=0,glesSubdraw=-1;
    std::string glesScope;
    bool glesShaderCompile=false;
    bool glesPostVs=false;
    bool glesSourcesAttached=false;
    std::string glesShaderDocument,glesShaderCompiledText;
    std::map<std::string,std::string> glesShaderApplied;
    Json glesShaderRequest;
    std::string glesShaderRequestKey;
    Json indirectParameters;
    std::map<int,std::vector<ResourceArtifact>> diagnosticResources;
    std::map<int,std::string> diagnosticErrors;
    std::string uvDetail;
    bool failed = false;
    std::optional<AndroidLockState> unlockRequired;
    bool retryReplay=false,retryDump=false,retryRevert=false;
    bool retryShaderReset=false,shaderReset=false;
    uint64_t resetShaderModule=0;
    uint32_t replayFrame = 0;
    std::string replayTarget;
    std::vector<AndroidDevice> devices;
    bool devicesUpdated = false;
    std::optional<AndroidInfo> deviceInfo;
    std::vector<ResourceArtifact> resources;
    uint64_t dumpBlock = 0;
    int dumpExecution = -1;
    std::optional<ResourcePage> resourcePage;
    std::filesystem::path resourceImage;
    std::optional<ResourceArtifact> mipResource;
    bool captureSetupReady = false;
    bool captureProbe = false;
    std::string captureSetupIssue, captureSetupError, captureRuntimeError;
    bool deferReplay = false;
    std::shared_ptr<LiveCaptureSession> liveSession;
    std::shared_ptr<D3D12Session> d3d12Session;
    std::shared_ptr<MeshData> mesh;
    std::string meshError;
    std::map<std::string, bool> toolReady;
    std::optional<CaptureSaveResult> savedCapture;
    std::vector<std::filesystem::path> completedCaptures;
    std::optional<GlesSessionResult> glesSession;
    bool glesSessionEnded = false;
    // Live shader diagnostics panel state.
    Json glesLiveStatus;
    std::string glesLiveMessage;
    std::filesystem::path glesLiveImage, glesLiveRecord;
};
class Workspace {
public:
    void OpenPerformance();
    void LoadPerformanceReport(const std::filesystem::path& path);
    void ClosePerformance() { perfPanelOpen_ = false; }
    bool PerformanceOpen() const { return perfPanelOpen_; }
    const Json& PerformanceResult() const { return perfResult_; }
    void Init(const std::filesystem::path& settingsDirectory);
    void Shutdown();
    void Draw();
    void Open(const std::string& path);
    void SelectEvent(size_t index, bool preserveImages = false);
    void SelectExecution(size_t index, bool preview = false);
    void LoadShader(const ShaderStage& stage);
    bool Busy() const;
    bool HasPendingWork() const { return pendingDraw_ || pendingFrame_ || deferredJob_.has_value() || !pendingOpen_.empty(); }
    const std::shared_ptr<Capture>& CurrentCapture() const { return capture_; }
    size_t SelectedEvent() const { return selectedEvent_; }
    const std::string& Status() const { return status_; }
    const TextEditor& Editor() const { return editor_; }
    const ImageViewer& ModifiedImage() const { return modifiedImage_; }
    const ImageViewer& BaselineImage() const { return image_; }
    const std::string& LastReplayTarget() const { return lastReplayTarget_; }
    const Json& GlesState() const { return glesState_; }
    const std::vector<ResourceArtifact>& Resources() const { return resources_; }
    const std::filesystem::path& ActiveCaptureSession() const { return captureSession_; }
    const std::map<std::string, std::string>& ConfiguredTools() const { return tools_; }
    int SelectedExecution() const { return selectedExecution_; }
    int DisplayedExecution() const { return displayedDraw_; }
    PanelState ExecutionState(size_t index)const{const auto state=executionStatuses_.find(index);return state==executionStatuses_.end()?PanelState::Inactive:state->second.state;}
    size_t ShaderDocumentCount()const{return shaderDocuments_.size();}
    const ImageViewer& SelectedImage() const {return resourceImage_;}
    const Json& ValidationReport() const {return validationReport_;}
#ifdef IMGUI_TEMPLATE_TESTS
    std::filesystem::path PreferencesPathForTests()const{return settingsDir_/"gfxrecon_preferences.json";}
    bool LiveInspectionOpenForTests() const { return inspection_.has_value(); }
    const ImageViewer* LiveInspectionScreenForTests() const { return inspection_ ? &inspection_->screen : nullptr; }
    // Identities Events currently displays, in display order.
    std::vector<std::string> LiveInspectionVisibleRowsForTests() const { return inspection_ ? inspection_->visible : std::vector<std::string>{}; }
    auto LiveInspectionSnapshotForTests() const {
        if (!inspection_) return Json::object();
        const auto& live = *inspection_;
        return Json{{"connected",live.connected},{"complete",live.complete},{"programs",live.programs},
            {"selected",live.selected},{"program",live.program},{"status",live.status},
            {"screen_samples",live.screenSamples},{"pulse_samples",live.pulseSamples},
            {"screen_during_pulse",live.pulseActiveAt != std::chrono::steady_clock::time_point{} &&
                live.screenAt >= live.pulseActiveAt && !live.pulseId.empty()},
            {"screen_after_pulse",live.screenAt >= live.pulseTerminalAt},
            {"thumbnail",std::any_of(live.thumbnails.begin(), live.thumbnails.end(),
                [&](const auto& entry) { return entry.first.rfind(live.selected + '|', 0) == 0 && entry.second.image.Width() > 0; })},
            {"read_only",live.editor.IsReadOnly()},
            {"connection",live.connection},{"inventory_error",live.inventoryError},{"selection_error",live.selectionError},
            {"action",live.actionMessage},{"pulse",live.pulseMessage},
            {"auto_solid",live.autoSolid},{"auto_solid_owned",live.ownedAutoSolid},
            // The Program ID palette this window owns: its page, and the slots the agent acknowledged.
            {"overlay_owned",live.overlayEpoch.has_value()},{"overlay_page",live.overlayPage},
            {"overlay_pages",live.overlayPageCount},
            {"overlay_slots", [&] {
                std::vector<unsigned> slots;
                if (live.status.is_object())
                    for (const auto& assignment : live.status.value("program_id_overlay", Json::object()).value("assignments", Json::array()))
                        slots.push_back(assignment.value("color_slot", 0u));
                return slots;
            }()}};
    }
    void SetDrawDiagnosticErrorForTests(int mode, const std::string& message){diagnosticErrors_[mode]=message;}
    void OpenImageForTests(const ResourceArtifact& asset){pendingImageSelection_=asset.metadata;}
    const Json& ImageMetadataForTests()const{return resourceMetadata_;}
    size_t ImageDocumentCountForTests()const{return imageTabs_.size();}
    void SetPerformanceFixture(Json value, bool supported = false) { perfResult_ = std::move(value); perfCapabilities_ = {{"available", supported}, {"detail", "Fixture: no device is queried"}}; perfFixture_ = true; perfPlotCache_.clear(); perfPlotsInitialized_ = false; perfSettingsRequest_ = perfResult_.is_object() ? -1 : 1; }
    const std::set<std::string>& PerformanceSelectedMetricsForTests() const { return perfPlotMetrics_; }
    void StartPerformanceJobFixture(uint32_t durationMs = 400);
    void SupersedePerformanceFixtureSelection() { ++selectionGeneration_; }
    void ClearPerformanceFixture() { perfFixture_ = false; perfResult_ = Json(); perfCapabilities_ = Json(); }
    void ConfigurePerformanceCaptureForTests(std::shared_ptr<Capture> capture, uint32_t frame, const std::string& serial);
    void ConfigureReplayFixture(const std::string& path){tools_["replay"]=path;RefreshToolAvailability();}
    std::string ConfigureD3D12ToolFixture(const std::string& path) {
        auto previous = tools_["d3d12_tools"]; tools_["d3d12_tools"] = path; RefreshToolAvailability(); return previous;
    }
    const std::string& CaptureErrorForTests() const { return captureError_; }
    void ClearD3D12CaptureForTests() {
        if(capture_&&capture_->IsD3D12()){
            capture_.reset(); ++selectionGeneration_; selectedEvent_=0; selectedExecution_=-1;
            pendingFrame_=0; pendingDraw_=false; InvalidateDrawResources(); mesh_.Release(); image_.Release();
            shader_={};glsl_.clear();assembly_.clear();shaderMetadata_.clear();shaderEditLimitation_.clear();editor_.SetText("");
            filterDirty_=true;
        }
    }
    void StartFrameReplayForTests(bool fresh=false){ReplayFrame(false,false,0,false,false,false,false,fresh);}
    void SetReplayDevicesForTests(std::vector<AndroidDevice> devices){devices_=std::move(devices);}
    void ConfigureArtifactTransportFixture(const std::string& path){tools_["artifact_transport"]=path;}
    void ConfigureAdbFixture(const std::string& path){tools_["adb"]=path;RefreshToolAvailability();}
    void SetCaptureUiFixture(std::vector<AndroidDevice> devices,std::optional<LiveCaptureState> state={},const std::string& history="old-phone"){
        captureUiFixture_=true;captureStateFixture_=std::move(state);devices_=std::move(devices);androidSerial_=history;captureMode_=0;capturePackage_="test.app";
        captureSerial_.clear();captureStyle_=0;captureLength_=3;captureSetupReady_=false;captureError_.clear();
        captureDiscoverPending_=captureInspectPending_=captureLaunchPending_=false;
    }
    void ClearCaptureUiFixture(){captureUiFixture_=false;captureStateFixture_.reset();devices_.clear();deviceInfo_.reset();androidSerial_.clear();captureSerial_.clear();captureError_.clear();captureRepairOpen_=false;captureDiscoverPending_=captureInspectPending_=captureLaunchPending_=captureResumeLaunch_=false;captureSelectFirst_=false;}
    void SetCaptureUiStateForTests(std::optional<LiveCaptureState> state){captureStateFixture_=std::move(state);}
    const std::string& CaptureSerialForTests()const{return captureSerial_;}
    const std::string& ReplaySerialForTests()const{return androidSerial_;}
    void LoadMeshFixture(std::shared_ptr<MeshData> data){const auto generation=selectionGeneration_;Start("Loading mesh fixture",[data,generation]{WorkspaceResult r;r.mesh=data;r.meshPreview=true;r.selectionGeneration=generation;return r;});}
    void LoadDrawFixture(const std::filesystem::path& directory){const auto generation=selectionGeneration_;const auto execution=selectedExecution_;const auto block=capture_->events[selectedEvent_].block;Start("Loading draw fixture",[directory,generation,execution,block]{WorkspaceResult r;r.replayResult=true;r.drawPreview=true;r.descriptorImages=true;r.resources=CollectResources(directory);r.selectionGeneration=generation;r.dumpExecution=execution;r.dumpBlock=block;return r;});}
#endif
    void SetReplayMode(ReplayMode mode);
#ifdef IMGUI_TEMPLATE_TESTS
    void SetValidationReplayForTests(bool enabled) { validationReplay_ = enabled; }
    bool ValidationReplayForTests() const { return validationReplay_; }
#endif
    void SetDrawVisualization(int mode,int subdraw=-1);
    int DrawVisualization()const{return drawVisualization_;}
    size_t CachedDrawModeCount()const{return diagnosticResources_.size();}
    const std::string& DrawUvDetail()const{return uvDetail_;}
    int ImageSidebar()const{return imageSidebar_;}
    int SelectedSubdraw()const{return selectedSubdraw_;}
    bool PhoneScreenOff()const{return phoneScreenOff_;}
    bool FullDrawReplay()const{return fullDrawReplay_;}
    void SetFullDrawReplay(bool full);
    const std::string& MemoryTranslation() const { return memoryTranslation_; }
    void SetMemoryTranslation(const std::string& mode);
    void RequestCapture();
    void RequestOpenLiveSession() { openLiveSessionPicker_ = true; }
    // The File menu greys out Live injection while a live session is attached or running.
    // A lost connection also frees the entry: the stale view cannot be used, so a new session
    // may be attached or launched.
    bool LiveInjectionBusy() const {
        return (inspection_.has_value() && inspection_->connected) || (glesSession_ && glesSession_->liveDiagnostics);
    }
    // A launched session opens the Live Inspection view by itself once it is ready.
    void RequestOpenLaunchedLiveSession() { openLaunchedLiveSession_ = true; }
    void AttachLiveSession(const std::filesystem::path& journal) { OpenGlesInspection(journal, true); }
    void RequestDetachLiveInspection();
    bool LiveInspectionOpen() const { return inspection_.has_value(); }
    void RequestTools() { showToolsSettings_ = true; }
    bool TakeToolsSettingsRequest() { const bool requested=showToolsSettings_;showToolsSettings_=false;return requested; }
    void DrawToolSettings();
    void DrawReplaySettings();
    void RequestReplayDevice() { openReplayDevice_ = true; }
    std::string ReplayDeviceLabel() const;
    void SaveCapture(bool saveAs = false);
    bool CanSaveCapture() const { return capture_ && (capture_->source.extension()==".gfxr" || capture_->source.extension()==".trace") && (!Busy()||autoReplayRunning_); }
    void ProbeTools();
    bool HasUnsavedEdits() const;
    void SelectFrame(uint32_t frame, bool render = true);
    void JumpToPipeline(uint64_t pipeline);
    uint32_t SelectedFrame() const { return static_cast<uint32_t>(frame_); }
    size_t ThumbnailCount() const { return frameImages_.size(); }
    uint64_t InspectedPipeline() const { return inspectedPipeline_; }
    void CancelJob();
    void DrawPanelStatuses();
    void ReportProblem(const std::string& title, const std::string& message, const std::string& key = {});
    bool ProblemDialogRequested() const;
    void OpenProblemDialog();
    void DrawProblemDialog();
    PanelState StateFor(const std::string& panel) const;
    PanelState FrameStateFor(uint32_t frame) const;
    bool Refreshing(const std::string& panel) const;
    size_t ImageDocumentCount()const{return imageTabs_.size();}
    int PipelineStage()const{return pipelineView_;}
    const ResourcePage& SelectedBuffer()const{return resourcePage_;}
    const Json& SelectedObject()const{return objectDetails_;}
    const MeshViewer& Mesh() const { return mesh_; }
    bool CaptureSessionActive() const;
    void EndCaptureSession(bool closeGame = false);
    void StopCaptureRecording();
    std::optional<LiveCaptureState> LiveState() const {
#ifdef IMGUI_TEMPLATE_TESTS
        if(captureUiFixture_)return captureStateFixture_;
#endif
        if (glesSession_) {
            LiveCaptureState s;
            const bool glesJob = Busy() && jobName_.find("GLES") != std::string::npos;
            s.phase = glesJob ? LivePhase::Recording : LivePhase::Armed;
            s.commandPending = glesJob;
            s.endingSession = Busy() && jobName_.find("Stopping GLES") != std::string::npos;
            s.gameRunning = true;
            s.detail = glesJob ? jobName_ : glesHistoryConsumed_ ? "Replayable capture saved. End session and relaunch for another capture." :
                "OpenGL ES session ready (PID " + glesSession_->pid + "). Play the game, then click Capture.";
            s.captures = completedCaptures_;
            return s;
        }
        if (d3d12Capture_) return D3D12LiveState();
        return liveCapture_ ? std::optional<LiveCaptureState>(liveCapture_->State()) : std::nullopt;
    }
private:
    void Start(const std::string& name, std::function<WorkspaceResult()> work, JobKind kind = JobKind::Tools, uint32_t frame = 0);
    void CompleteOperation(PanelState state, const std::string& detail);
    void Poll();
    void DrawEvents();
    void DrawPerformance();
    void StartPerformance(bool discover);
    void DrawPipeline();
    void BuildGlesPipelineView(Json& info,Json& state,std::vector<ShaderStage>& stages)const;
    bool PrepareGlesShaderDocument();
    void DrawShader();
    void DrawResources();
    void DrawMesh();
    void DrawReplayDeviceDialog();
    void SetReplayDevice(ReplayMode mode, const std::string& serial);
    void ClearReplayViews();
    void DrawFrames();
    void DrawFrameActions(uint32_t frame);
    void CompileShader();
    void ResetShader();
    void ResetShaderText();
    void ReplayFrame(bool dump = false, bool revert = false, uint32_t requestedFrame = 0, bool thumbnailOnly = false, bool meshPreview = false, bool drawPreview = false, bool descriptorImages = false, bool fresh = false);
    void ReplayGlesFrame(uint32_t requestedFrame = 0, int execution = -1,const Json& shaderOverride = Json::object(),const std::map<std::string,std::string>& applied = {},bool postVs=false);
    void ReplayOpenGlFrame(uint32_t frame, int execution = -1, const Json& shaderOverride = Json::object(),
                           const std::map<std::string,std::string>& applied = {});
    void LoadReplayImage(const std::filesystem::path& file, const std::vector<ResourceArtifact>& resources,
                         bool depthPreview = false);
    GlesReplayOptions GlesReplaySettings() const;
    void EditGlShader(int operation);
    static void CheckOpenGlShaderResult(const GlesReplayResult& result);
    void LoadGlesApplicationSources();
    void TriggerGlesCaptureGui();
    void EndGlesCaptureGui(bool closeGame = true);
    void GlesLiveAction(const std::string& action, const std::vector<GlesLiveRule>& rules = {}, const std::string& label = {});
    void DrawGlesLivePanel();
    void DrawOpenGlesInspection();
    void OpenGlesInspection(const std::filesystem::path& path, bool borrowed);
    void DetachGlesInspection();
    void ShutdownGlesInspection();
    void PollGlesInspection();
    void PauseGlesInspectionReads();
    void DrawGlesLiveEvents();
    void DrawGlesLiveShaders();
    void DrawGlesLiveImage();
    struct InspectionReply {
        GlesLiveDiagnosticsResult diagnostic;
    };
    using InspectionWorker = GlesLiveWorker<InspectionReply>;
    void StartGlesScreenStream();
    void DrawGlesScreenStatus();
    void RequestGlesInspection(InspectionWorker::Lane lane, std::string action, GlesLiveDiagnosticsOptions options = {});
    void RefreshGlesInventory();
    void SelectGlesProgram(const std::string& identity);
    void StartGlesLocate(const std::string& identity, std::optional<uint32_t> fbo = {});
    void UpdateGlesAutoSolid();
    void RevertGlesAutoSolid();
    void UpdateGlesProgramId(const char* operation);
    void RequestGlesThumbnail(const Json& binding, std::string key);
    void FinishGlesThumbnail(Image image, std::string error);
    void DrawImages();
    void DrawReplayUnlock();
    void ResetImageDocuments();
    void InvalidateDrawResources();
    void ShowDrawVisualization();
    void DrawBoundImages(const char* id,bool compact = false);
    void DrawStageImages(const std::string& stage,bool outputs);
    void DrawStageSamplers(const ShaderStage& stage,const Execution* execution);
    void ShowShaderDocument(const WorkspaceResult& document,bool focus);
    std::string InspectionCacheKey(size_t execution) const;
    void CacheInspection(const WorkspaceResult& result);
    bool RestoreInspection(size_t execution);
    void ScheduleFrameReplay();
    void ApplyCandidate();
    void SaveConfiguration() const;
    void RefreshDevices();
    void DrawCapture();
    void DrawBuffer();
    void OpenResource(const ResourceArtifact& artifact, uint64_t offset = 0,bool activate = true);
    void SelectImageMip(uint32_t mip);
    void SelectGlesImageView(uint32_t mip,uint32_t layer,uint32_t face,uint32_t slice);
    void InvalidateImageView();
    void RestoreImageSelection();
    void StartCapture();
    void StartLiveCapture();
    void DrawLiveCapture();
    void DrawCompletedCapture(const std::filesystem::path& file);
    void RequestCaptureSave(const std::filesystem::path& source, bool saveAs);
    std::filesystem::path CaptureSaveDestination(const std::filesystem::path& source);
    void PollLiveCapture();
    void SelectCaptureDevice(bool first=false);
    bool CaptureTargetLocked() const;
    bool DesktopOpenGlCapture() const;
    bool DesktopD3D12Capture() const;
    LiveCaptureState D3D12LiveState() const;
    D3D12SessionOptions D3D12Options() const;
    void DrawCaptureDevice();
    void DrawCaptureSetup();
    void DrawCaptureEnvironment();
    void PollCaptureSetup();
    void InstallReplayApk(bool sample = false);
    void CheckCaptureSetup(bool launchAfter=false);
    void SetCaptureProgress(const std::string& phase);
    void RefreshRecoveries();
    static WorkspaceResult ImportCapture(const std::filesystem::path& file, const std::filesystem::path& session,
                                         const std::map<std::string, std::string>& tools, const std::atomic_bool* cancel);
    void RefreshToolAvailability();
    bool ToolAvailable(const std::string& name) const;
    std::filesystem::path settingsDir_, sessionsDir_, session_;
    std::map<std::string, std::string> tools_, versions_;
    std::map<std::string, bool> toolReady_;
    std::future<WorkspaceResult> job_;
    std::optional<WorkspaceResult> blockedReplay_;
    bool openReplayUnlock_=false;
    struct DeferredJob { std::string name; std::function<WorkspaceResult()> work; JobKind kind; uint32_t frame; };
    std::optional<DeferredJob> deferredJob_;
    std::atomic_bool cancel_{false};
    std::string jobName_, status_ = "Open a GFXReconstruct capture or shader to begin.";
    std::string loggedStatus_;
    struct Problem { std::string title, message; };
    std::deque<Problem> problems_;
    std::map<std::string, std::string> reportedProblems_;
    int problemDialogFrame_ = -1;
    bool problemDialogRequested_ = false;
    bool problemDialogSettingsRequested_ = false;
    std::map<std::string, PanelStatus> panelStatuses_;
    std::map<uint32_t, PanelStatus> frameStatuses_;
    std::map<size_t,PanelStatus> executionStatuses_;
    int jobExecution_ = -1;
    bool revealPipeline_ = false;
    std::map<std::string,std::shared_ptr<WorkspaceResult>> shaderDocuments_;
    std::string autoShaderStage_ = "VK_SHADER_STAGE_FRAGMENT_BIT";
    uint32_t jobFrame_ = 0;
    std::vector<std::string> jobPanels_;
    std::shared_ptr<Capture> capture_;
    size_t selectedEvent_ = 0;
    std::string arguments_;
    int frame_ = 0;
    int selectedExecution_ = -1;
    bool submittedOnly_ = true;
    uint64_t selectionGeneration_ = 1;
    bool onlyDraws_ = false;
    bool showToolsSettings_ = false, openReplayDevice_ = false;
    bool openPerf_ = false, perfPanelOpen_ = false, perfJob_ = false, perfFixture_ = false;
    bool perfCompare_ = true;
    bool perfCollectCounters_ = false;
    int perfSwapchain_ = 0, perfFrame_ = 1, perfRuns_ = 1, perfPeriodUs_ = 1000;
    Json perfCapabilities_, perfResult_;
    std::string perfProgress_, perfValidationError_;
    bool glesProgramCache_ = true;
    bool glesWarmupPending_ = true;
    int glesCompilerWorkers_ = 8;
    std::mutex perfProgressMutex_;
    std::set<std::string> perfPlotMetrics_;
    ImGuiTextFilter perfMetricFilter_;
    std::string perfSelectionAnchor_;
    std::map<std::string, PerformanceSeries> perfPlotCache_;
    double perfPlotMin_ = 0, perfPlotMax_ = 1;
    bool perfFitPlots_ = true, perfPlotsInitialized_ = false;
    int perfSettingsRequest_ = 0;
    ImGuiTextFilter eventFilter_;
    std::vector<size_t> filteredRows_;
    bool filterDirty_ = true;
    TextEditor editor_;
    ImFont* editorFont_ = nullptr;
    std::string glsl_, assembly_, originalGlsl_, originalAssembly_, reflection_;
    std::string capturedSource_, shaderMetadata_, exportedGlsl_, exportedAssembly_;
    std::string shaderEditLimitation_;
    ShaderStage shader_;
    int representation_ = 0;
    bool readOnly_ = true;
    bool dirty_ = false;
    bool resetShaderScroll_ = false;
    std::string shaderPath_, shaderSearch_;
    ImageViewer image_;
    MeshViewer mesh_;
    bool focusMesh_ = false;
    uint64_t meshGeneration_ = 0, meshRequestGeneration_ = 0;
    uint32_t meshInstance_ = 0;
    bool glesMeshScreen_ = false;
    std::optional<std::pair<uint64_t, uint32_t>> glesPostVsRequest_;
    std::string meshDiagnostic_;
    ImageViewer modifiedImage_;
    ImageViewer differenceImage_;
    int comparisonMode_ = 0;
    std::filesystem::path candidate_;
    std::string candidateText_;
    std::map<uint64_t, std::filesystem::path> activeOverrides_;
    bool hasComparison_ = false;
    ReplayMode replayMode_ = ReplayMode::Automatic;
    bool optimizeReplay_ = true;
    bool validationReplay_ = false, d3d12ValidationReplay_ = false;
    bool phoneScreenOff_ = false;
    bool fullDrawReplay_ = false;
    std::string memoryTranslation_ = "default";
    Json validationReport_;
    Json glesState_ = Json::object();
    std::string glesShaderStage_,glesShaderDocumentKey_,glesShaderProgramKey_,glesShaderInterfaceKey_,glesShaderObjectLabel_;
    bool glesShaderAssociatedSource_=false;
    struct GlesShaderDocument {std::string original,text,compiled,applied,programKey,stage;bool readOnly=true;std::string exported;};
    std::map<std::string,GlesShaderDocument> glesShaderDocuments_;
    std::map<std::string,Json> glesShaderRequests_;
    std::map<int,std::filesystem::path> glesDiagnosticImages_;
    std::map<int,Json> glesDiagnosticReports_;
    Json glesOriginalState_=Json::object();
    std::string glesDiagnosticScope_;
    int glesDisplayedMode_ = 0;
    std::string androidSerial_, lastReplayTarget_;
    std::vector<AndroidDevice> devices_;
    std::optional<AndroidInfo> deviceInfo_;
    bool showCapture_ = false, captureInProgress_ = false, captureSetupReady_ = false;
    std::string captureSerial_, captureSetupIssue_;
    bool captureSelectFirst_=false,captureDiscoverPending_=false,captureInspectPending_=false;
    bool captureLaunchPending_=false,captureResumeLaunch_=false,captureRepairOpen_=false,captureOpenTools_=false,captureFocusTools_=false;
    bool captureSettingsVisited_=false;
#ifdef IMGUI_TEMPLATE_TESTS
    bool captureUiFixture_=false;
    std::optional<LiveCaptureState> captureStateFixture_;
#endif
    std::string captureError_, capturePhase_;
    std::mutex capturePhaseMutex_;
    std::filesystem::path captureSession_;
    std::vector<std::filesystem::path> completedCaptures_;
    std::map<std::filesystem::path,std::filesystem::path> savedCaptures_;
    std::shared_ptr<LiveCaptureSession> liveCapture_;
    std::shared_ptr<D3D12Session> d3d12Capture_;
    D3D12SessionState d3d12State_;
    std::future<D3D12SessionState> d3d12Poll_;
    std::chrono::steady_clock::time_point d3d12NextPoll_{};
    enum class D3D12Action { None, Capture, Stop, End };
    D3D12Action d3d12Action_ = D3D12Action::None;
    bool d3d12TriggerPending_ = false;
    bool d3d12Ending_ = false;
    std::optional<GlesSessionResult> glesSession_;
    struct GlesInspection {
        std::filesystem::path path;
        std::optional<GlesLiveSessionInfo> session;
        bool borrowed = true, connected = false;
        std::string connection, inventoryError, selectionError, actionMessage;
        std::optional<uint64_t> ownedGeneration;
        std::string ownedIdentity, mutation, mutationIdentity, pulseId, pulseMessage;
        bool autoSolid = true, ownedAutoSolid = false, autoRevertFailed = false;
        bool startOverlayAfterRevert = false, detachAfterAutoSolid = false;
        std::string autoSolidTarget;
        std::string overlaySecret, overlayMessage;
        std::optional<uint64_t> overlayEpoch;
        std::vector<std::pair<std::string, unsigned>> overlayAssignments;
        // Verified render-side scope per assignment, parallel to overlayAssignments. Only sent to an
        // agent that advertises live_program_id_scope_protocol.
        std::vector<std::optional<uint32_t>> overlayAssignmentFbos;
        // The base-pass target the user explicitly verified for Program ID, as an exact context and
        // framebuffer pair rather than an index: framebuffer names are context-local, and an index
        // into an observed list would silently point at a different target after a refresh.
        std::string overlaySceneContext;
        uint32_t overlaySceneFramebuffer = 0;
        bool overlaySceneChosen = false;
        // Which page of the ranked scene programs the active palette shows.
        size_t overlayPage = 0, overlayPageCount = 0;
        std::chrono::steady_clock::time_point nextOverlayRenewal{};
        bool pulseUncertain = false, scopeHighlight = false;
        std::chrono::steady_clock::time_point nextHealth{};
        Json programs = Json::array(), incoming = Json::array(), program, status;
        std::string snapshot, selected, search;
        // Display names belong to live program identities, not row positions or sort order.
        std::map<std::string, std::string> programNames;
        std::string renameIdentity, renameDraft;
        // Rows currently shown by Events, in display order, for tests and later swatch mapping.
        std::vector<std::string> visible;
        uint64_t matched = 0, frame = 0, incomingFrame = 0;
        bool loading = false, complete = false, evidenceRefresh = false;
        TextEditor editor;
        std::string editorKey, view = "solid";
        int stage = 0;
        std::map<std::string, std::string> drafts;
        ImageViewer screen;
        std::chrono::steady_clock::time_point screenAt{}, pulseActiveAt{}, pulseTerminalAt{};
        bool imageVisible = false;
        // User-dragged width of the Image panel's Inputs sidebar; 0 keeps the default.
        float inputsWidth = 0;
        // Failed mirror attempts since the last delivered frame; one is retried before reporting.
        int videoRetries = 0;
        unsigned screenSamples = 0, pulseSamples = 0;
        struct Thumbnail {
            ImageViewer image;
            GlesLiveThumbnailRetry retry;
            std::string error;
            std::chrono::steady_clock::time_point lastUsed;
        };
        static constexpr size_t kThumbnailLimit = 12; // at most 12 MiB RGBA on CPU and on GPU
        std::map<std::string, Thumbnail> thumbnails;
        std::string previewKey, previewSampler;
        std::chrono::steady_clock::time_point nextThumbnail{};
    };
    bool SendGlesProgramIdPage(GlesInspection& live, const GlesLiveObservedTarget& target);
    std::optional<GlesInspection> inspection_;
    InspectionWorker inspectionWorker_;
    GlesLiveStream screenStream_;
    bool openLiveSessionPicker_ = false, openLaunchedLiveSession_ = false, liveInjectLaunch_ = false, liveInjectProbed_ = false;
    std::string liveSessionPath_;
    int captureApi_ = 0;
    bool glesFullHistory_ = true;
    bool glesRetainShaderSources_ = true;
    static constexpr int kDefaultGlesHistoryMiB = 3072;
    static constexpr int kDefaultGlesHistorySeconds = 1800;
    int glesHistoryMiB_ = kDefaultGlesHistoryMiB;
    int glesHistorySeconds_ = kDefaultGlesHistorySeconds;
    bool glesHistoryConsumed_ = false;
    // Live shader diagnostics panel: the last view and match text are remembered across sessions.
    bool glesLiveEnabled_ = false;
    bool glesLiveDraws_ = false;
    int glesLiveView_ = 0;
    std::string glesLiveMatch_;
    std::set<std::string> glesLiveSelection_;
    Json glesLiveStatus_;
    std::string glesLiveMessage_;
    std::filesystem::path glesLiveImage_, glesLiveRecord_;
    int captureStyle_ = 0;
    int captureLength_ = 3;
    std::string liveCaptureDetail_;
    int captureMode_ = 0;
    int captureDesktopApi_ = 0; // Vulkan, OpenGL, D3D12
    std::string capturePackage_, captureArguments_, captureFrames_ = "1-3";
    std::string captureExecutable_, captureWorkingDirectory_, windowsArguments_;
    std::vector<std::filesystem::path> recoveries_,displayRecoveries_;
    std::vector<ResourceArtifact> resources_;
    ResourcePage resourcePage_;
    Json resourceMetadata_,bufferMetadata_,objectDetails_;
    std::string objectLabel_;
    ImageViewer resourceImage_;
    std::vector<ResourceArtifact> imageTabs_;
    std::optional<Json> pendingImageSelection_;
    int imageTab_ = -1;
    bool imageTabRequest_ = false;
    int imageSidebar_ = 1;
    // User-dragged width of the capture-mode Image side panel; 0 keeps the default.
    float imageSidebarWidth_ = 0;
    std::map<std::filesystem::path,ImageViewer> assetThumbnails_;
    std::set<std::filesystem::path> failedThumbnails_;
    int imageView_ = 0;
    bool drawHasInputs_ = false;
    std::filesystem::path selectedDrawImage_;
    uint64_t imageShownGeneration_ = 0;
    uint64_t imageViewGeneration_ = 1;
    uint64_t resourceOffset_ = 0, dumpBlock_ = 0;
    int dumpExecution_ = -1;
    uint64_t shaderSelectionGeneration_ = 0;
    int resourceMode_ = 0, resourceTab_ = 0, scalarType_ = 4, bufferColumns_ = 4, bufferStride_ = 16;
    bool resourceTabRequest_ = false;
    int pipelineView_ = 6;
    using ExecutionTree = std::map<uint32_t, std::map<uint64_t, std::map<std::string, std::vector<size_t>>>>;
    ExecutionTree executionTree_;
    bool revealExecution_ = false;
    bool focusShader_ = false, focusPipeline_ = false, autoReplayRunning_ = false;
    bool focusImage_ = false, focusResources_ = false;
    bool focusFrames_ = true;
    bool previewPaused_ = false, jobFailed_ = false;
    std::string pendingOpen_;
    uint64_t inspectedPipeline_ = 0;
    uint32_t pendingFrame_ = 0, currentReplayFrame_ = 0;
    bool pendingDraw_ = false;
    std::chrono::steady_clock::time_point drawRequestedAt_;
    int displayedDraw_ = -1;
    bool displayedDepthPreview_ = false;
    int drawVisualization_=0,selectedSubdraw_=-1;
    int preferredGlVisualization_=0;
    Json indirectParameters_;
    std::map<int,std::vector<ResourceArtifact>> diagnosticResources_;
    std::map<int,std::string> diagnosticErrors_;
    std::string uvDetail_;
    int diagnosticExecution_=-1,diagnosticSubdraw_=-1;
    struct CachedInspection {
        std::string key; WorkspaceResult result; uint64_t bytes = 0;
        std::map<std::filesystem::path, std::string> hashes;
    };
    std::list<CachedInspection> inspectionCache_;
    std::string displayedInspectionKey_;
    uint64_t inspectionCacheBytes_ = 0;
    std::vector<uint32_t> thumbnailQueue_;
    std::map<uint32_t, std::string> failedFrames_;
    struct FramePreview { ImageViewer image; std::string target; bool modified = false; };
    std::map<uint32_t, FramePreview> frameImages_;
};
} // namespace gfx
