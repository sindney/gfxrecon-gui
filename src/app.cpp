#include "app.h"

#include "core/log.h"
#include "gui/themes.h"
#include "platform/dialogs.h"
#include "platform/platform.h"
#include "platform/os_layer.h"

#include <imgui_internal.h> // DockBuilder for the default layout

namespace tpl {

void App::Init(const std::string& settingsPath) {
    settingsPath_ = settingsPath;
    settings_ = LoadSettings(settingsPath_);
    // Apply the new workspace once, including installations with the old stacked
    // layout. Subsequent theme/layout choices remain user preferences.
    if (settings_.uiDefaultsVersion < 1) {
        settings_.themeIndex = 0; // Programmer
        settings_.uiDefaultsVersion = 1;
        RequestDefaultLayout();
    }
    if (settings_.uiDefaultsVersion < 6) {
        settings_.uiDefaultsVersion = 6;
        RequestDefaultLayout();
    }
    workspace_.Init(std::filesystem::u8path(settingsPath_).parent_path());
    ApplyTheme(settings_.themeIndex);
    Log::Instance().SetMinLevel((LogLevel)settings_.logLevel);
    logToFile_ = settings_.logToFile;
    if (logToFile_)
        Log::Instance().SetFileOutput(logFilePath(), true);
}

void App::Shutdown() {
    workspace_.Shutdown();
    settings_.themeIndex = CurrentThemeIndex();
    settings_.logLevel = (int)Log::Instance().MinLevel();
    settings_.logToFile = logToFile_;
    SaveSettings(settings_, settingsPath_);
}

std::string App::logFilePath() const {
    // Keep logs in the settings directory, outside the signed bundle on macOS.
    size_t pos = settingsPath_.find_last_of("/\\");
    std::string dir = pos == std::string::npos ? "." : settingsPath_.substr(0, pos);
    return dir + "/logs/gfxrecon_gui.log";
}

bool App::Draw() {
    // ImGui normalizes the platform shortcut modifier to Ctrl, including Command on macOS.
    if (!ImGui::GetTopMostPopupModal()) {
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_P))
            showCommandPalette_ = !showCommandPalette_;
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_O))
            pendingCommand_ = Command::OpenFile;
    }

    DrawMenuBar();
    DrawDockspace();

    // Add your tool's commands here and handle them in ExecuteCommand().
    static const std::vector<CommandPaletteEntry> commands = {
        {static_cast<int>(Command::OpenFile), "Open File..."},
        {static_cast<int>(Command::OpenLiveSession), "Live injection..."},
        {static_cast<int>(Command::DetachLiveSession), "Detach Live Session"},
        {static_cast<int>(Command::Capture), "Capture application..."},
        {static_cast<int>(Command::SaveCapture), "Save capture"},
        {static_cast<int>(Command::SaveCaptureAs), "Save capture as..."},
        {static_cast<int>(Command::CancelJob), "Cancel current operation"},
        {static_cast<int>(Command::Performance), "Perf"},
        {static_cast<int>(Command::OpenWindowsSample), "Open Windows triangle sample"},
        {static_cast<int>(Command::OpenAndroidSample), "Open Android triangle sample"},
        {static_cast<int>(Command::OpenMeshSample), "Open indexed cube mesh sample"},
        {static_cast<int>(Command::OpenIndirectSample), "Open indirect draw visualization sample"},
        {static_cast<int>(Command::Settings), "Settings..."},
        {static_cast<int>(Command::ToggleConsole), "Toggle Console"},
        {static_cast<int>(Command::ResetLayout), "Reset Layout"},
        {static_cast<int>(Command::About), "About"},
        {static_cast<int>(Command::Exit), "Exit"},
    };
    if (auto command = commandPalette_.Draw(showCommandPalette_, commands))
        pendingCommand_ = static_cast<Command>(*command);
    // Dispatch outside menu/palette windows so popups share the root ID scope.
    if (pendingCommand_) {
        ExecuteCommand(*pendingCommand_);
        pendingCommand_.reset();
    }

    if (showConsole_)
        console_.Draw(&showConsole_);

    workspace_.Draw();
    if(activateFrames_ && !workspace_.LiveInspectionOpen()){
        if(auto* frames=ImGui::FindWindowByName("Frames");frames&&frames->Active){
            ImGui::SetWindowFocus("Frames");activateFrames_=false;
        }
    }
    workspace_.DrawPanelStatuses();
    const auto& capture = workspace_.CurrentCapture();
    const auto title = workspace_.LiveInspectionOpen() ? std::string("Live Inspection - GFXReconstruct Inspector") :
        capture ? capture->source.filename().u8string() + " - GFXReconstruct Inspector" : "GFXReconstruct Inspector";
    if (title != windowTitle_) { windowTitle_ = title; os::SetWindowTitle(title); }

    DrawSettings();

    AboutInfo about{"GFXReconstruct Inspector", GFXRECON_GUI_VERSION, lastOpenedFile_};
    ShowAboutModal(about);

    return !quitRequested_;
}

void App::DrawMenuBar() {
    if (!ImGui::BeginMainMenuBar())
        return;

    if (ImGui::BeginMenu("File")) {
        if (ImGui::MenuItem("Open...", PLATFORM_MACOS ? "Cmd+O" : "Ctrl+O"))
            pendingCommand_ = Command::OpenFile;
        // One entry into live mode. It is greyed out while a session is attached or running, and
        // comes back when the connection is lost or the session is detached.
        if (ImGui::MenuItem("Live injection...", nullptr, false, !workspace_.LiveInjectionBusy())) pendingCommand_ = Command::OpenLiveSession;
        if (ImGui::MenuItem("Capture application...")) pendingCommand_ = Command::Capture;
        if (ImGui::MenuItem("Save capture",nullptr,false,workspace_.CanSaveCapture())) pendingCommand_=Command::SaveCapture;
        if (ImGui::MenuItem("Save capture as...",nullptr,false,workspace_.CanSaveCapture())) pendingCommand_=Command::SaveCaptureAs;
        if (ImGui::MenuItem("Cancel current operation", nullptr, false, workspace_.Busy() || workspace_.CaptureSessionActive())) pendingCommand_ = Command::CancelJob;
        if (ImGui::BeginMenu("Samples")) {
            const auto samples = std::filesystem::u8path(ResourceDirectory()) / "samples";
            if (ImGui::MenuItem("Windows triangle (3 frames)", nullptr, false, std::filesystem::is_regular_file(samples / "windows-triangle.gfxr")))
                pendingCommand_ = Command::OpenWindowsSample;
            if (ImGui::MenuItem("Android triangle (3 frames)", nullptr, false, std::filesystem::is_regular_file(samples / "android-triangle.gfxr")))
                pendingCommand_ = Command::OpenAndroidSample;
            if (ImGui::MenuItem("Indexed cube (mesh)", nullptr, false, std::filesystem::is_regular_file(samples / "indexed-cube.gfxr")))
                pendingCommand_ = Command::OpenMeshSample;
            if (ImGui::MenuItem("Indirect triangles (draw visualization)", nullptr, false, std::filesystem::is_regular_file(samples / "indirect-triangles.gfxr")))
                pendingCommand_ = Command::OpenIndirectSample;
            ImGui::EndMenu();
        }
        ImGui::Separator();
        if (ImGui::MenuItem("Settings..."))
            pendingCommand_ = Command::Settings;
        if (ImGui::MenuItem("Command Palette...", PLATFORM_MACOS ? "Cmd+P" : "Ctrl+P"))
            showCommandPalette_ = true;
        ImGui::Separator();
        if (ImGui::MenuItem("Exit"))
            pendingCommand_ = Command::Exit;
        ImGui::EndMenu();
    }

    if (ImGui::BeginMenu("View")) {
        if (ImGui::MenuItem("Perf", nullptr, workspace_.PerformanceOpen())) {
            if (workspace_.PerformanceOpen()) workspace_.ClosePerformance();
            else pendingCommand_ = Command::Performance;
        }
        if (ImGui::MenuItem("Console", nullptr, showConsole_))
            pendingCommand_ = Command::ToggleConsole;
        if (ImGui::MenuItem("Reset Layout"))
            pendingCommand_ = Command::ResetLayout;
        ImGui::EndMenu();
    }

    if (ImGui::BeginMenu("Help")) {
        if (ImGui::MenuItem("About"))
            pendingCommand_ = Command::About;
        ImGui::EndMenu();
    }

    ImGui::EndMainMenuBar();
}

void App::ExecuteCommand(Command command) {
    switch (command) {
    case Command::OpenFile:
        if (auto path = OpenFileDialog("All files", "*")) {
            lastOpenedFile_ = *path;
            workspace_.Open(*path);
            LOGI("app") << "Open picked: " << *path;
        }
        break;
    case Command::OpenLiveSession:
        // Guarded here too: the palette and any other caller must not open a second session.
        if (!workspace_.LiveInjectionBusy()) workspace_.RequestOpenLiveSession();
        break;
    case Command::DetachLiveSession: workspace_.RequestDetachLiveInspection(); break;
    case Command::Settings: showSettings_ = true; settingsTabRequest_ = 0; break;
    case Command::Capture: workspace_.RequestCapture(); break;
    case Command::SaveCapture: workspace_.SaveCapture(false); break;
    case Command::SaveCaptureAs: workspace_.SaveCapture(true); break;
    case Command::CancelJob: workspace_.CancelJob(); break;
    case Command::Performance: workspace_.OpenPerformance(); break;
    case Command::OpenWindowsSample:
    case Command::OpenAndroidSample:
    case Command::OpenMeshSample:
    case Command::OpenIndirectSample:
        lastOpenedFile_ = (std::filesystem::u8path(ResourceDirectory()) / "samples" /
            (command == Command::OpenWindowsSample ? "windows-triangle.gfxr" : command == Command::OpenMeshSample ? "indexed-cube.gfxr" : command == Command::OpenIndirectSample ? "indirect-triangles.gfxr" : "android-triangle.gfxr")).u8string();
        workspace_.Open(lastOpenedFile_); break;
    case Command::ToggleConsole: showConsole_ = !showConsole_; break;
    case Command::ResetLayout: RequestDefaultLayout(); break;
    case Command::About: OpenAboutPopup(); break;
    case Command::Exit: quitRequested_ = true; break;
    }
}

void App::DrawSettings() {
    if(workspace_.TakeToolsSettingsRequest()){showSettings_=true;settingsTabRequest_=1;}
    if(showSettings_){ImGui::OpenPopup("Settings");showSettings_=false;}
    const auto* viewport=ImGui::GetMainViewport();
    const auto available=viewport->WorkSize;
    const float font=ImGui::GetFontSize();
    ImGui::SetNextWindowPos(viewport->GetCenter(),ImGuiCond_FirstUseEver,ImVec2(.5f,.5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(font*52,available.x*.94f),std::min(font*40,available.y*.85f)),ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(std::min(font*34,available.x*.94f),std::min(font*20,available.y*.9f)),
                                       ImVec2(available.x*.94f,available.y*.9f));
    bool open=true;
    if(!ImGui::BeginPopupModal("Settings",&open,ImGuiWindowFlags_NoDocking|ImGuiWindowFlags_NoScrollbar|ImGuiWindowFlags_NoScrollWithMouse))return;

    int activeTab=settingsActiveTab_;
    if(ImGui::BeginTabBar("settings-tabs")){
        if(ImGui::BeginTabItem("General",nullptr,ImGuiTabItemFlags_NoPushId|(settingsTabRequest_==0?ImGuiTabItemFlags_SetSelected:ImGuiTabItemFlags_None))){
            activeTab=0;
            ImGui::EndTabItem();
        }
        if(ImGui::BeginTabItem("Tools and devices",nullptr,ImGuiTabItemFlags_NoPushId|(settingsTabRequest_==1?ImGuiTabItemFlags_SetSelected:ImGuiTabItemFlags_None))){
            activeTab=1;
            ImGui::EndTabItem();
        }
        settingsTabRequest_=-1;
        ImGui::EndTabBar();
    }

    // Keep the tab bar and Close button visible while longer content scrolls.
    const float footer=ImGui::GetFrameHeight()+ImGui::GetStyle().ItemSpacing.y*3+1;
    if(activeTab!=settingsActiveTab_)ImGui::SetNextWindowScroll(ImVec2(0,0));
    settingsActiveTab_=activeTab;
    if(ImGui::BeginChild("settings-content",ImVec2(0,-footer))){
        if(activeTab==0)DrawGeneralSettings();
        else workspace_.DrawToolSettings();
    }
    ImGui::EndChild();

    ImGui::Separator();
    if (ImGui::Button("Close", ImVec2(120, 0)))
        ImGui::CloseCurrentPopup();
    if(ImGui::IsKeyPressed(ImGuiKey_Escape)&&ImGui::GetTopMostPopupModal()==ImGui::GetCurrentWindow())ImGui::CloseCurrentPopup();

    if (workspace_.ProblemDialogRequested()) workspace_.OpenProblemDialog();
    workspace_.DrawProblemDialog();
    ImGui::EndPopup();
}

void App::DrawGeneralSettings(){
    ImGui::SeparatorText("Editor");
    // Theme picker.
    if (ImGui::BeginCombo("Theme", kThemes[CurrentThemeIndex()].displayName)) {
        for (int i = 0; i < (int)kThemesCount; ++i) {
            if (ImGui::Selectable(kThemes[i].displayName, CurrentThemeIndex() == i)) {
                ApplyTheme(i);
                LOGI("app") << "theme: " << kThemes[i].displayName;
            }
        }
        ImGui::EndCombo();
    }

    ImGui::SeparatorText("Replay");
    int drawReplay=workspace_.FullDrawReplay()?1:0;
    if(ImGui::Combo("Draw replay",&drawReplay,"Light (on demand)\0Full (all views)\0"))workspace_.SetFullDrawReplay(drawReplay==1);
    ImGui::SetItemTooltip("Light loads the selected view and its required passes.\nFull preloads all six views for instant switching.\nFetched views stay cached with either setting.");
    const char* memoryModes[] = {"default", "none", "remap", "realign", "rebind"};
    int memoryMode = 0;
    for (int i = 0; i < IM_ARRAYSIZE(memoryModes); ++i) if (workspace_.MemoryTranslation() == memoryModes[i]) memoryMode = i;
    ImGui::BeginDisabled(workspace_.Busy());
    if (ImGui::Combo("Memory translation", &memoryMode, "Default\0None\0Remap\0Realign\0Rebind\0")) workspace_.SetMemoryTranslation(memoryModes[memoryMode]);
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("Cross-device memory compatibility. Remap chooses compatible memory types; Realign/Rebind adapt allocations further.\nDefault preserves platform behavior (local macOS: Rebind; Windows/Android: None).\nChanging mode clears replay-derived views and separates caches. No silent fallback.");

    workspace_.DrawReplaySettings();

    ImGui::SeparatorText("Logging");
    // Logger minimum level.
    const char* levelNames[] = {"Error", "Warn", "Info", "Debug"};
    int level = (int)Log::Instance().MinLevel();
    if (ImGui::Combo("Log level", &level, levelNames, 4))
        Log::Instance().SetMinLevel((LogLevel)level);

    if (ImGui::Checkbox("Log to file", &logToFile_)) {
        if (logToFile_) {
            std::string path = logFilePath();
            if (Log::Instance().SetFileOutput(path, true)) {
                LOGI("app") << "logging to " << path;
            } else {
                LOGE("app") << "cannot open log file " << path;
                logToFile_ = false;
            }
        } else {
            LOGI("app") << "log file output off";
            Log::Instance().ClearFileOutput();
        }
    }
    if (logToFile_)
        ImGui::TextDisabled("%s", logFilePath().c_str());

}

void App::DrawDockspace() {
    ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->WorkPos);
    ImGui::SetNextWindowSize(viewport->WorkSize);
    ImGui::SetNextWindowViewport(viewport->ID);

    ImGuiWindowFlags flags = ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoTitleBar |
                             ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize |
                             ImGuiWindowFlags_NoMove |
                             ImGuiWindowFlags_NoBringToFrontOnFocus |
                             ImGuiWindowFlags_NoNavFocus;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::Begin("##dockspace-host", nullptr, flags);
    ImGui::PopStyleVar(2);

    ImGuiID dockspaceId = ImGui::GetID("MainDockspace");

    // Frame strip, event column, pipeline canvas, inspector tabs and diagnostics.
    if (resetLayout_) {
        resetLayout_ = false;
        ImGui::DockBuilderRemoveNode(dockspaceId);
        ImGui::DockBuilderAddNode(dockspaceId, ImGuiDockNodeFlags_DockSpace);
        ImGui::DockBuilderSetNodePos(dockspaceId, ImGui::GetCursorScreenPos());
        ImGui::DockBuilderSetNodeSize(dockspaceId, ImGui::GetContentRegionAvail());
        const ImGuiID rootId = dockspaceId;
        ImGuiID footerId = ImGui::DockBuilderSplitNode(dockspaceId, ImGuiDir_Down,
                                                       0.24f, nullptr, &dockspaceId);
        ImGuiID leftId = ImGui::DockBuilderSplitNode(dockspaceId, ImGuiDir_Left,
                                                     0.22f, nullptr, &dockspaceId);
        ImGui::DockBuilderDockWindow("Events", leftId);
        for(const auto* name:{"Image","Pipeline","Shader","Mesh","Resources","Perf"})ImGui::DockBuilderDockWindow(name,dockspaceId);
        ImGui::DockBuilderDockWindow("Console", footerId);
        ImGui::DockBuilderDockWindow("Frames", footerId);
        ImGui::DockBuilderFinish(rootId);
        dockspaceId = rootId;
    }
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(ImGui::GetFontSize(), ImGui::GetStyle().FramePadding.y));
    ImGui::DockSpace(dockspaceId, ImVec2(0, 0), ImGuiDockNodeFlags_PassthruCentralNode);
    ImGui::PopStyleVar();
    if (workspace_.ProblemDialogRequested()) workspace_.OpenProblemDialog();
    workspace_.DrawProblemDialog();
    ImGui::End();
}

} // namespace tpl
