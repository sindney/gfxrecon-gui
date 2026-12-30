// Smoke tests driving the real app UI via the Dear ImGui Test Engine.
#include "app.h"
#include "core/log.h"
#include "gui/about.h"
#include "gui/themes.h"
#include "platform/platform.h"
#include "platform/dialogs.h"
#include "core/artifacts.h"
#include "gui/editor_input.h"
#include "platform/os_layer.h"
#include "replay/perf_session.h"
#include "gui/image_viewer.h"
#include "core/image_io.h"
#ifdef IMGUI_TEMPLATE_OSLAYER_SDL3
#include <SDL3/SDL.h>
#endif

#include <imgui_te_context.h>
#include <imgui_te_engine.h>
#include <imgui_te_internal.h>
#include <imgui_internal.h>
#include <imgui_capture_tool.h>
#include <implot.h>
#include <implot_internal.h>

#include <cstdio>
#include <string>
#include <vector>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <cstdlib>
#include <algorithm>
#include <chrono>
#include <thread>
#include <cmath>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#undef LoadImage
#undef Yield
#endif
#ifdef __APPLE__
#include <OpenGL/gl.h>
#else
#include <GL/gl.h>
#endif

namespace tpl {
namespace {
constexpr ImGuiKeyChord kShortcutModifier = ImGuiMod_Ctrl;
std::optional<std::string> captureSaveChoice;
std::string captureSaveDefaultName,captureSaveDefaultFolder;
std::optional<std::string> CaptureSaveDialog(const char*,const char*,const char* name,const char* folder) {
    captureSaveDefaultName=name?name:"";captureSaveDefaultFolder=folder?folder:"";return captureSaveChoice;
}
ImGuiWindow* EditorWindow() {
    for (auto* window : GImGui->Windows)
        if (window->Active && std::string(window->Name).rfind("Shader/source-editor_", 0) == 0) return window;
    return nullptr;
}
void WaitForWorkspace(ImGuiTestContext* ctx, gfx::Workspace& workspace) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(180);
    do {
        ctx->Yield(); std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if (!workspace.Busy() && !workspace.HasPendingWork()) { ctx->Yield(2); if (!workspace.Busy() && !workspace.HasPendingWork()) return; }
    } while (std::chrono::steady_clock::now() < deadline && !ctx->IsError());
}
void WaitForInspectionControls(ImGuiTestContext* ctx, gfx::Workspace& workspace) {
    WaitForWorkspace(ctx, workspace);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while ((workspace.Refreshing("Pipeline") || workspace.Refreshing("Image") || workspace.Refreshing("Mesh") ||
            workspace.Refreshing("Resources")) && std::chrono::steady_clock::now() < deadline && !ctx->IsError()) {
        ctx->Yield(); std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    IM_CHECK(!workspace.Refreshing("Pipeline") && !workspace.Refreshing("Image") &&
             !workspace.Refreshing("Mesh") && !workspace.Refreshing("Resources"));
}
template<class F> bool WaitForCondition(ImGuiTestContext* ctx, F predicate, int seconds = 180) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    while (std::chrono::steady_clock::now() < deadline && !ctx->IsError()) {
        ctx->Yield(); std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if (predicate()) { ctx->Yield(3); return true; }
    }
    ctx->LogError("Timed out waiting for committed inspector state");
    return false;
}
uint64_t ImageDifference(const gfx::ImageViewer& a, const gfx::ImageViewer& b) {
    if (a.Width() != b.Width() || a.Height() != b.Height() || a.Width() <= 0) return UINT64_MAX;
    uint64_t changed = 0;
    for (int y = 0; y < a.Height(); ++y) for (int x = 0; x < a.Width(); ++x)
        if (a.Pixel(x, y) != b.Pixel(x, y)) ++changed;
    return changed;
}
void CheckTestModal(ImGuiTestContext* ctx) {
    const auto* modal = ImGui::GetTopMostPopupModal();
    if (modal) ctx->LogError("Test started with modal '%s'", modal->Name);
    IM_CHECK(modal == nullptr);
}
void CaptureTargetAction(ImGuiTestContext* ctx,gfx::Workspace& workspace,const std::string& label){
    WaitForWorkspace(ctx,workspace);ctx->SetRef("//Capture application");ctx->ItemClick("##capture-device");
    ctx->SetRef("//$FOCUSED");ctx->ItemClick(label.c_str());ctx->Yield(2);WaitForWorkspace(ctx,workspace);ctx->SetRef("//Capture application");
}
void CloseCaptureControls(ImGuiTestContext* ctx){ctx->WindowClose("//Capture application");ctx->Yield(2);}
void EndCaptureChoice(ImGuiTestContext* ctx,bool closeApp){
    ctx->SetRef("//Capture application");ctx->ItemClick("End session");ctx->SetRef("//End session");
    ctx->ItemClick(closeApp?"Yes":"No");ctx->SetRef("//Capture application");
}
bool ComboDiscovered(ImGuiTestContext* ctx, const char* control, const char* label) {
    ctx->MouseMove(control);
    ctx->ItemClick(control);
    ctx->Yield(2);
    ImGuiTestItemList items;
    ctx->GatherItems(&items, "//$FOCUSED", -1);
    for (const auto& item : items) if (std::strcmp(item.DebugLabel, label) == 0) {
        ctx->ItemClick(item.ID);
        ctx->Yield(2);
        return !ctx->IsError();
    }
    ctx->LogError("Missing combo item %s", label);
    return false;
}
bool ComboByKeyboard(ImGuiTestContext* ctx, const char* control, int delta) {
    ctx->MouseMove(control);
    ctx->ItemClick(control);
    ctx->Yield(2);
    ctx->SetInputMode(ImGuiInputSource_Keyboard);
    for (int i = 0; i < delta; ++i) ctx->KeyPress(ImGuiKey_DownArrow);
    ctx->KeyPress(ImGuiKey_Enter);
    ctx->SetInputMode(ImGuiInputSource_Mouse);
    ctx->Yield(3);
    return !ctx->IsError();
}
std::vector<std::string> PerfLogSnapshot() {
    std::vector<std::string> result;
    for (const auto& record : Log::Instance().RecentRecords())
        if (record.category == "perf") result.push_back(record.formatted);
    return result;
}
bool PerfLogAdded(const std::vector<std::string>& before) {
    for (const auto& record : Log::Instance().RecentRecords())
        if (record.category == "perf" && std::find(before.begin(), before.end(), record.formatted) == before.end()) return true;
    return false;
}
bool PerfWarningAdded(const std::vector<std::string>& before) {
    for (const auto& record : Log::Instance().RecentRecords())
        if (record.category == "perf" && record.level == LogLevel::Warn &&
            std::find(before.begin(), before.end(), record.formatted) == before.end()) return true;
    return false;
}
std::string VisibleUiText(ImGuiTestContext* ctx) {
    ImGui::LogToBuffer(0);
    // Capture the complete frames, including tooltip windows. The default
    // logger stops and clears its buffer when the current window ends.
    GImGui->LogWindow = nullptr; ctx->Yield(2);
    const std::string text = GImGui->LogBuffer.c_str(); ImGui::LogFinish(); return text;
}
void ReviewScreenshot(ImGuiTestContext* ctx,const char* suffix){
    if(std::getenv("GFXRECON_GUI_DEMO_VIDEO")&&ctx->CaptureArgs->InOutputFile[0])return;
    const auto folder=std::getenv("GFXRECON_GUI_REVIEW_DIR");if(!folder)return;    std::filesystem::create_directories(std::filesystem::u8path(folder));ctx->Yield(4);
    const auto path=std::filesystem::u8path(folder)/(std::string(suffix)+".png");const auto* viewport=ImGui::GetMainViewport();ctx->CaptureReset();
    const int flags=std::string(suffix)=="phone-unlock-notice"||(std::string(suffix)=="settings-dialog"||std::string(suffix)=="settings-tools"||std::string(suffix)=="replay-device")||std::string(suffix).find("problem")!=std::string::npos||std::string(suffix).find("dialog")!=std::string::npos||std::string(suffix).find("menu")!=std::string::npos||std::string(suffix).rfind("perf-popup",0)==0||std::string(suffix).rfind("capture-",0)==0?ImGuiCaptureFlags_IncludePopups:0;
    ctx->CaptureArgs->InCaptureRect=ImRect(viewport->Pos,ImVec2(viewport->Pos.x+viewport->Size.x,viewport->Pos.y+viewport->Size.y));
    std::snprintf(ctx->CaptureArgs->InOutputFile,sizeof(ctx->CaptureArgs->InOutputFile),"%s",path.u8string().c_str());IM_CHECK(ctx->CaptureScreenshot(flags));
}
void FrameAction(ImGuiTestContext* ctx, const char* action, int frame = 1) {
    ImGui::SetWindowFocus("Frames"); ctx->Yield(2);
    ctx->SetRef("//Frames");
    auto* strip = ctx->WindowInfo("//Frames/frame-strip").Window;
    IM_CHECK(strip != nullptr);
    const auto seed = ImHashData(&frame, sizeof(frame), strip->ID);
    ctx->ItemClick(ImHashStr("##Frame thumbnail", 0, seed), ImGuiMouseButton_Right);
    ctx->SetRef("//$FOCUSED");
    if (std::string(action).find('/') != std::string::npos) ctx->MenuClick(action);
    else ctx->ItemClick(action);
}
void ReplayDeviceAction(ImGuiTestContext* ctx,gfx::Workspace& workspace,const char* target,bool render=true){
    ctx->SetRef("//Events");ctx->ItemClick("##event-replay-device");WaitForWorkspace(ctx,workspace);
    ctx->SetRef("//Replay device");ctx->ItemClick(target);ctx->ItemClick("Close");
    if(render)FrameAction(ctx,"Render frame");
}

ImGuiWindow* SettingsContent(ImGuiTestContext* ctx) {
    auto* content = ctx->WindowInfo("//Settings/settings-content").Window;
    if (!content) {
        if (const auto* modal = ImGui::GetTopMostPopupModal())
            ctx->LogError("Settings unavailable; active modal is '%s'", modal->Name);
        else
            ctx->LogError("Settings unavailable; no settings-content window");
        IM_CHECK_RETV(content != nullptr, nullptr);
    }
    return content;
}
ImGuiID SettingsItem(ImGuiTestContext* ctx,const char* label){
    auto* content = SettingsContent(ctx);
    return content ? ctx->GetID(label, content->ID) : 0;
}
void SettingsCombo(ImGuiTestContext* ctx,const char* value){
    auto* content = SettingsContent(ctx);
    if (!content) return;
    ctx->SetRef(content);ctx->ComboClick(value);ctx->SetRef("//Settings");
}

void ClickFrame(ImGuiTestContext* ctx, int frame) {
    ImGui::SetWindowFocus("Frames"); ctx->Yield(2);
    auto* strip = ctx->WindowInfo("//Frames/frame-strip").Window;
    IM_CHECK(strip != nullptr);
    const auto seed = ImHashData(&frame, sizeof(frame), strip->ID);
    ctx->ItemClick(ImHashStr("##Frame thumbnail", 0, seed));
}
void ShaderAction(ImGuiTestContext* ctx, const char* action) {
    ImGui::SetWindowFocus("Shader"); ctx->Yield(2);
    ctx->SetRef("//Shader"); ctx->ItemClick("More");
    ctx->SetRef("//$FOCUSED"); ctx->ItemClick(action); ctx->PopupCloseAll();
}
void ToggleSubmitted(ImGuiTestContext* ctx) {
    ctx->SetRef("//Events"); ctx->ItemClick("Filters");
    ctx->SetRef("//$FOCUSED"); ctx->ItemClick("Submitted executions"); ctx->PopupCloseAll();
    ctx->SetRef("//Events");
}
template<class F>bool WaitLive(ImGuiTestContext* ctx,gfx::Workspace& workspace,F predicate){
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(35);
    while(std::chrono::steady_clock::now()<deadline&&!ctx->IsError()){
        ctx->Yield();std::this_thread::sleep_for(std::chrono::milliseconds(5));const auto state=workspace.LiveState();
        if(state&&state->phase==gfx::LivePhase::Failed){ctx->LogError("%s",state->detail.c_str());return false;}
        if(state&&predicate(*state))return true;
    }return false;
}
struct ImageEncodingFixture {
    gfx::ImageViewer viewer, baseline, modified, thumbnail;
    std::filesystem::path directory;
    std::string error;
    int source = 0;
    bool initialized = false, finish = false, cleaned = false, uploadedMatches = false, loadSaved = false;
};
bool UploadedImageMatchesDisplay(const gfx::ImageViewer& image) {
    // Inspect the texture submitted by the real Draw() path. All GL calls are
    // made by GuiFunc on the application's main context, never TestFunc.
    for (auto* child : ImGui::GetCurrentWindow()->DC.ChildWindows) {
        for (const auto& command : child->DrawList->CmdBuffer) {
            if (!command.ElemCount || command.UserCallback || command.TexRef._TexData) continue;
            const auto texture = static_cast<GLuint>(command.GetTexID());
            if (!texture || !glIsTexture(texture)) continue;
            GLint previous = 0, width = 0, height = 0;
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous); glBindTexture(GL_TEXTURE_2D, texture);
            glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &width);
            glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &height);
            if (width != image.Width() || height != image.Height()) { glBindTexture(GL_TEXTURE_2D, previous); continue; }
            GLint alignment = 0, rowLength = 0, skipRows = 0, skipPixels = 0;
            glGetIntegerv(GL_PACK_ALIGNMENT, &alignment); glGetIntegerv(GL_PACK_ROW_LENGTH, &rowLength);
            glGetIntegerv(GL_PACK_SKIP_ROWS, &skipRows); glGetIntegerv(GL_PACK_SKIP_PIXELS, &skipPixels);
            glPixelStorei(GL_PACK_ALIGNMENT, 1); glPixelStorei(GL_PACK_ROW_LENGTH, 0);
            glPixelStorei(GL_PACK_SKIP_ROWS, 0); glPixelStorei(GL_PACK_SKIP_PIXELS, 0);
            std::vector<unsigned char> uploaded(static_cast<size_t>(width) * height * 4);
            glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, uploaded.data());
            glPixelStorei(GL_PACK_ALIGNMENT, alignment); glPixelStorei(GL_PACK_ROW_LENGTH, rowLength);
            glPixelStorei(GL_PACK_SKIP_ROWS, skipRows); glPixelStorei(GL_PACK_SKIP_PIXELS, skipPixels);
            glBindTexture(GL_TEXTURE_2D, previous);
            for (int y = 0; y < height; ++y) for (int x = 0; x < width; ++x) {
                const auto displayed = image.DisplayPixel(x, y); const auto offset = (static_cast<size_t>(y) * width + x) * 4;
                if (!std::equal(displayed.begin(), displayed.end(), uploaded.begin() + offset)) return false;
            }
            return true;
        }
    }
    return false;
}
}

#if PLATFORM_MACOS
void RegisterMacTests(ImGuiTestEngine* engine);
#endif

void RegisterAppTests(ImGuiTestEngine* engine, App* app) {
    (void)app;
    for (int index = 0; index < engine->TestsAll.Size; ++index) {
        auto* test = engine->TestsAll[index];
        if (test->GuiFunc) continue;
        test->GuiFunc = [](ImGuiTestContext* ctx) {
            if (ctx->FirstGuiFrame) CheckTestModal(ctx);
        };
    }
    ImGuiTest* t = nullptr;
#if PLATFORM_MACOS
    if (std::getenv("GFXRECON_GUI_FURY_OPENGL_TRACE")) {
        t = IM_REGISTER_TEST(engine, "opengl", "Fury shadow draw displays the depth attachment");
        t->UserData = app;
        t->TestFunc = [](ImGuiTestContext* ctx) {
            auto& workspace = static_cast<App*>(ctx->Test->UserData)->Workspace();
            workspace.Open(std::getenv("GFXRECON_GUI_FURY_OPENGL_TRACE"));
            WaitForWorkspace(ctx, workspace);
            const auto capture = workspace.CurrentCapture();
            IM_CHECK(capture && capture->IsDesktopGl());
            const auto draw = std::find_if(capture->executions.begin(), capture->executions.end(), [&](const auto& selected) {
                return capture->events[selected.event].block == 18897;
            });
            IM_CHECK(draw != capture->executions.end());
            const auto execution = static_cast<int>(draw - capture->executions.begin());
            workspace.SelectExecution(static_cast<size_t>(execution), true);
            WaitForWorkspace(ctx, workspace);
            IM_CHECK_EQ(workspace.DisplayedExecution(), execution);
            IM_CHECK_EQ(workspace.BaselineImage().Width(), 2048);
            IM_CHECK_EQ(workspace.BaselineImage().Height(), 2048);
            IM_CHECK(VisibleUiText(ctx).find("Selected draw depth") != std::string::npos);
            IM_CHECK(workspace.BaselineImage().HasDepthValues());
            IM_CHECK_EQ(workspace.GlesState().at("call").get<uint64_t>(), 18895);
            IM_CHECK(workspace.GlesState().at("textures").empty());
            ImGui::SetWindowFocus("Image"); ctx->Yield(3);
            ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window);
            IM_CHECK(ComboDiscovered(ctx,"##draw-visualization","Depth pass & fail"));
            WaitForWorkspace(ctx,workspace);
            IM_CHECK_EQ(workspace.DrawVisualization(),3);
            IM_CHECK(workspace.GlesState().at("diagnostic").at("available")==true);
            IM_CHECK(!workspace.BaselineImage().HasDepthValues());
            ReviewScreenshot(ctx,"fury-depth-pass-fail");
            ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window);
            IM_CHECK(ComboDiscovered(ctx,"##draw-visualization","Original"));
            IM_CHECK(workspace.BaselineImage().HasDepthValues());
            ImGui::SetWindowFocus("Pipeline"); ctx->Yield(3); ctx->SetRef("//Pipeline");
            ctx->ItemClick("**/VTX"); ctx->ItemClick("**/Mesh");
            IM_CHECK(WaitForCondition(ctx, [&] { return !workspace.Busy() && workspace.Mesh().InputVertexCount() == 65187; }, 15));

            const auto lighting = std::find_if(capture->executions.begin(), capture->executions.end(), [&](const auto& selected) {
                return capture->events[selected.event].block == 19270;
            });
            IM_CHECK(lighting != capture->executions.end());
            workspace.SelectExecution(static_cast<size_t>(lighting - capture->executions.begin()), true);
            WaitForWorkspace(ctx, workspace);
            const auto& state = workspace.GlesState();
            IM_CHECK_EQ(state.at("call").get<uint64_t>(), 19268);
            IM_CHECK_EQ(state.at("textures").size(), 6);
            IM_CHECK_EQ(workspace.BaselineImage().Width(), 1280);

            ImGui::SetWindowFocus("Pipeline"); ctx->Yield(3); ctx->SetRef("//Pipeline");
            ctx->ItemClick("**/FS");
            ReviewScreenshot(ctx,"fury-pipeline");
            ctx->ItemClick("**/View shader"); ctx->Yield(3);
            IM_CHECK(workspace.Editor().GetText().find("gbuffer_depth") != std::string::npos);
            IM_CHECK(workspace.Editor().IsReadOnly());
            ReviewScreenshot(ctx,"fury-glsl");

            ImGui::SetWindowFocus("Pipeline"); ctx->Yield(3); ctx->SetRef("//Pipeline");
            ctx->ItemClick("**/shader unit 3 | gbuffer_depth");
            IM_CHECK_EQ(workspace.SelectedImage().Width(), 1280);
            IM_CHECK(workspace.SelectedImage().HasDepthValues());

            ImGui::SetWindowFocus("Pipeline"); ctx->Yield(3); ctx->SetRef("//Pipeline");
            ctx->ItemClick("**/FB"); ctx->ItemClick("**/COLOR 0");
            IM_CHECK_EQ(workspace.SelectedImage().Width(), 1280);
            IM_CHECK(!workspace.SelectedImage().HasDepthValues());
            ReviewScreenshot(ctx,"fury-output");

            ImGui::SetWindowFocus("Pipeline"); ctx->Yield(3); ctx->SetRef("//Pipeline");
            ctx->ItemClick("**/VTX"); ctx->ItemClick("**/Mesh");
            IM_CHECK(WaitForCondition(ctx, [&] { return !workspace.Busy() && workspace.Mesh().InputVertexCount() == 6; }, 15));
            ReviewScreenshot(ctx,"fury-mesh");
            const auto original=workspace.BaselineImage().Pixel(640,360);
            const auto resourceCount=workspace.Resources().size();
            const char* modes[]{"Original","Solid coverage","Wireframe","Depth pass & fail","UV density","Orange outline"};
            for(int mode=1;mode<=5;++mode){
                ImGui::SetWindowFocus("Image"); ctx->Yield(3);
                ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window);
                IM_CHECK(ComboDiscovered(ctx,"##draw-visualization",modes[mode]));
                WaitForWorkspace(ctx,workspace);
                IM_CHECK_EQ(workspace.DrawVisualization(),mode);
                IM_CHECK(workspace.GlesState().at("diagnostic").at("available")==true);
                IM_CHECK_EQ(workspace.Resources().size(),resourceCount);
                if(mode==2)ReviewScreenshot(ctx,"fury-wireframe");
                if(mode==4){
                    IM_CHECK(workspace.GlesState().at("diagnostic").at("uv_basis").at("varying")=="out_uv.xy");
                    ReviewScreenshot(ctx,"fury-uv-density");
                }
            }
            IM_CHECK_EQ(workspace.CachedDrawModeCount(),6);
            ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window);
            IM_CHECK(ComboDiscovered(ctx,"##draw-visualization","Original"));
            IM_CHECK(workspace.BaselineImage().Pixel(640,360)==original);

            const auto selectMode = [&](const char* mode) {
                ImGui::SetWindowFocus("Image"); ctx->Yield(3);
                ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window);
                return ComboDiscovered(ctx, "##draw-visualization", mode);
            };
            IM_CHECK(selectMode("Wireframe"));
            WaitForWorkspace(ctx, workspace);
            workspace.SelectExecution(static_cast<size_t>(execution), true);
            WaitForWorkspace(ctx, workspace);
            IM_CHECK_EQ(workspace.DisplayedExecution(), execution);
            IM_CHECK_EQ(workspace.DrawVisualization(), 2);
            IM_CHECK_EQ(workspace.GlesState().at("call").get<uint64_t>(), 18895);
            IM_CHECK(workspace.GlesState().at("diagnostic").at("mode") == "wire");

            // The startup draw has an Original preview and no diagnostic state.
            workspace.SelectExecution(0, true);
            WaitForWorkspace(ctx, workspace);
            IM_CHECK_EQ(workspace.DisplayedExecution(), 0);
            IM_CHECK(workspace.BaselineImage().Width() > 0);
            IM_CHECK(workspace.GlesState().empty());
            IM_CHECK_EQ(workspace.DrawVisualization(), 0);

            const auto lightingExecution = static_cast<size_t>(lighting - capture->executions.begin());
            workspace.SelectExecution(lightingExecution, true);
            WaitForWorkspace(ctx, workspace);
            IM_CHECK_EQ(workspace.DrawVisualization(), 2);
            IM_CHECK(workspace.GlesState().at("diagnostic").at("mode") == "wire");

            workspace.SelectExecution(0, true);
            WaitForWorkspace(ctx, workspace);
            IM_CHECK_EQ(workspace.DrawVisualization(), 0);
            IM_CHECK(selectMode("Original"));
            workspace.SelectExecution(lightingExecution, true);
            WaitForWorkspace(ctx, workspace);
            IM_CHECK_EQ(workspace.DrawVisualization(), 0);
            IM_CHECK(!workspace.GlesState().contains("diagnostic"));
            IM_CHECK(workspace.BaselineImage().Pixel(640,360)==original);
            IM_CHECK(ImGui::GetTopMostPopupModal() == nullptr);
        };
    }
#endif
#ifdef _WIN32
    if(std::getenv("GFXRECON_GUI_GLES_COLD_INDEX")){
        t=IM_REGISTER_TEST(engine,"gles","real native GLES cold index cancellation and retry");t->UserData=app;
        t->TestFunc=[](ImGuiTestContext* ctx){
            auto& w=static_cast<App*>(ctx->Test->UserData)->Workspace();
            const auto expected=std::filesystem::u8path(w.ConfiguredTools().at("gles_index")).filename().wstring();DWORD owned=0;
            auto findOwned=[&]{
                const auto snapshot=CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS,0);if(snapshot==INVALID_HANDLE_VALUE)return false;
                PROCESSENTRY32W entry{};entry.dwSize=sizeof(entry);
                if(Process32FirstW(snapshot,&entry))do{if(entry.th32ParentProcessID==GetCurrentProcessId()&&_wcsicmp(entry.szExeFile,expected.c_str())==0){owned=entry.th32ProcessID;break;}}while(Process32NextW(snapshot,&entry));
                CloseHandle(snapshot);return owned!=0;
            };
            w.Open(std::getenv("GFXRECON_GUI_GLES_COLD_INDEX"));IM_CHECK(WaitForCondition(ctx,findOwned,30));IM_CHECK(w.Busy());
            w.CancelJob();WaitForWorkspace(ctx,w);
            auto exited=[&]{const auto process=OpenProcess(SYNCHRONIZE,FALSE,owned);if(!process)return true;const bool done=WaitForSingleObject(process,0)==WAIT_OBJECT_0;CloseHandle(process);return done;};
            IM_CHECK(WaitForCondition(ctx,exited,5));IM_CHECK(!w.CurrentCapture());
            const auto cache=w.PreferencesPathForTests().parent_path()/"sessions/cache";
            if(std::filesystem::exists(cache))for(const auto& directory:std::filesystem::directory_iterator(cache))IM_CHECK(!std::filesystem::exists(directory.path()/"cache.json"));
            w.Open(std::getenv("GFXRECON_GUI_GLES_COLD_INDEX"));WaitForWorkspace(ctx,w);
            IM_CHECK(w.CurrentCapture()&&w.CurrentCapture()->IsGles());IM_CHECK(w.CurrentCapture()->events.size()==9456);IM_CHECK(w.CurrentCapture()->executions.size()==476);
            IM_CHECK(w.CurrentCapture()->header.at("replay").at("first_call")==23498829);IM_CHECK(w.BaselineImage().Width()>0);
            ReviewScreenshot(ctx,"gles-native-cold-index-retry");
        };
    }
#endif
    if(std::getenv("GFXRECON_GUI_GLES_DIAGNOSTIC_FIXTURE")&&std::getenv("GFXRECON_GUI_GLES_SERIAL")){
        t=IM_REGISTER_TEST(engine,"gles","real GLES diagnostic modes and exact Original restore");t->UserData=app;
        t->TestFunc=[](ImGuiTestContext* ctx){
            auto& w=static_cast<App*>(ctx->Test->UserData)->Workspace();w.SetReplayMode(gfx::ReplayMode::Android);
            ctx->SetRef("//Events");ctx->ItemClick("##event-replay-device");WaitForWorkspace(ctx,w);ctx->SetRef("//Replay device");ctx->ItemClick((std::string(std::getenv("GFXRECON_GUI_GLES_SERIAL"))+" (device)").c_str());ctx->ItemClick("Close");
            w.Open(std::getenv("GFXRECON_GUI_GLES_DIAGNOSTIC_FIXTURE"));WaitForWorkspace(ctx,w);w.SelectExecution(0,true);WaitForWorkspace(ctx,w);
            IM_CHECK(w.GlesState().at("mesh").at("instance_count")==2);IM_CHECK(w.GlesState().at("diagnostic_capabilities").at("modes").size()==5);
            ctx->WindowFocus("//Events");ctx->Yield(3);
            const auto capture = w.CurrentCapture();
            const int eventIndex = static_cast<int>(capture->executions.at(0).event);
            const auto& event = capture->events.at(eventIndex);
            const auto eventLabel = std::to_string(event.block) + "  " + event.name + " (4 tris)";
            IM_CHECK(event.drawCounts && event.drawCounts->triangles==4);
            ctx->SetRef("//Events");ToggleSubmitted(ctx);
            ctx->ItemInputValue("##event-filter",std::to_string(event.block).c_str());ctx->Yield(3);
            auto* eventWindow = ctx->WindowInfo("//Events/event-list").Window;
            IM_CHECK(eventWindow!=nullptr);
            const auto row = ImHashStr(eventLabel.c_str(),0,ImHashData(&eventIndex,sizeof(eventIndex),eventWindow->ID));
            ctx->MouseMove(row);ctx->SleepNoSkip(ImGui::GetStyle().HoverDelayNormal+.2f,1.0f/60);
            const auto tooltip=VisibleUiText(ctx);
            IM_CHECK(tooltip.find("Triangles from draw arguments: 4")!=std::string::npos);
            IM_CHECK(tooltip.find("Indices per instance: 6")!=std::string::npos);
            IM_CHECK(tooltip.find("Instances: 2")!=std::string::npos);
            ctx->SetRef("//Events");ctx->ItemInputValue("##event-filter","");ToggleSubmitted(ctx);
            w.SelectExecution(0,true);WaitForWorkspace(ctx,w);
            const int width=w.BaselineImage().Width(),height=w.BaselineImage().Height();std::vector<std::array<unsigned char,4>> original;
            for(int y=0;y<height;++y)for(int x=0;x<width;++x)original.push_back(w.BaselineImage().Pixel(x,y));
            const char* labels[]{"Original","Solid coverage","Wireframe","Depth pass & fail","UV density","Orange outline"};
            auto choose=[&](int mode){ImGui::SetWindowFocus("Image");ctx->Yield(3);ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window);IM_CHECK(ComboDiscovered(ctx,"##draw-visualization",labels[mode]));WaitForWorkspace(ctx,w);IM_CHECK(w.DrawVisualization()==mode);};
            auto changed=[&]{size_t count=0;for(int y=0;y<height;++y)for(int x=0;x<width;++x)count+=original[size_t(y)*width+x]!=w.BaselineImage().Pixel(x,y);return count;};
            for(int mode=1;mode<=5;++mode){choose(mode);IM_CHECK(w.GlesState().at("diagnostic").at("available")==true);IM_CHECK(changed()>100);ReviewScreenshot(ctx,(std::string("gles-diagnostic-")+std::to_string(mode)).c_str());}
            choose(0);IM_CHECK(changed()==0);ReviewScreenshot(ctx,"gles-diagnostic-original-restored");
            choose(3);IM_CHECK(w.Status().find("cached")!=std::string::npos);choose(0);IM_CHECK(changed()==0);
            // An input view is never replaced with a diagnostic mask.
            auto input=std::find_if(w.Resources().begin(),w.Resources().end(),[](const auto& a){return a.metadata.value("uniform",std::string{})=="u_mip";});IM_CHECK(input!=w.Resources().end());w.OpenImageForTests(*input);choose(1);
            IM_CHECK(w.SelectedImage().Width()==8&&w.SelectedImage().Height()==4);const auto pixel=w.SelectedImage().Pixel(0,0);IM_CHECK(pixel[0]==30&&pixel[1]==180&&pixel[2]==40);
            choose(0);
            // Mode caches must follow the applied shader, and Reset must still
            // restore the capture rather than the latest diagnostic program.
            ImGui::SetWindowFocus("Pipeline");ctx->Yield(3);ctx->SetRef("//Pipeline");ctx->ItemClick("**/FS");ctx->ItemClick("**/View shader");ctx->Yield(3);ctx->SetRef("//Shader");
            const auto source=w.Editor().GetText();ctx->ItemClick("Edit");ctx->Yield(2);ImGuiWindow* editor=nullptr;
            for(auto* window:GImGui->Windows)if(window->Active&&std::string(window->Name).rfind("Shader/source-editor",0)==0)editor=window;
            IM_CHECK(editor);ctx->MouseMoveToPos(editor->InnerRect.GetCenter());ctx->MouseClick();ctx->KeyPress(kShortcutModifier|ImGuiKey_A);
            ctx->KeyChars("#version 300 es\nprecision highp float;layout(location=0) out vec4 outColor;void main(){outColor=vec4(0,1,0,1);}");ctx->Yield(3);
            ctx->ItemClick("Compile");WaitForWorkspace(ctx,w);ctx->SetRef("//Shader");ctx->ItemClick("Apply");WaitForWorkspace(ctx,w);
            IM_CHECK(w.GlesState().contains("effective_program"));const auto green=w.BaselineImage().Pixel(60,64);IM_CHECK(green[1]>240&&green[0]<10&&green[2]<10);
            std::vector<std::array<unsigned char,4>> edited;for(int y=0;y<height;++y)for(int x=0;x<width;++x)edited.push_back(w.BaselineImage().Pixel(x,y));
            choose(1);IM_CHECK(w.GlesState().contains("effective_program"));choose(0);
            for(int y=0;y<height;++y)for(int x=0;x<width;++x)if(edited[size_t(y)*width+x]!=w.BaselineImage().Pixel(x,y)){IM_CHECK(false);return;}
            ImGui::SetWindowFocus("Shader");ctx->Yield(3);ctx->SetRef("//Shader");ctx->ItemClick("Reset shader");WaitForWorkspace(ctx,w);IM_CHECK(changed()==0);IM_CHECK(w.Editor().GetText()==source);
            w.SelectExecution(1,true);WaitForWorkspace(ctx,w);IM_CHECK(w.DisplayedExecution()==1&&w.DrawVisualization()==0);
            choose(2);
            for (const auto execution : {2, 0}) {
                w.SelectExecution(execution,true);WaitForWorkspace(ctx,w);
                IM_CHECK(w.DisplayedExecution()==execution&&w.DrawVisualization()==2);
                IM_CHECK(w.GlesState().at("diagnostic").at("mode")=="wire");
            }
        };
    }
    if(std::getenv("GFXRECON_GUI_SHARED_VK_CAPTURE")&&std::getenv("GFXRECON_GUI_SHARED_VK_CALL")&&std::getenv("GFXRECON_GUI_GLES_SERIAL")){
        t=IM_REGISTER_TEST(engine,"gles","shared inspector actual Vulkan comparison");t->UserData=app;
        t->TestFunc=[](ImGuiTestContext* ctx){
            auto& w=static_cast<App*>(ctx->Test->UserData)->Workspace();w.SetReplayMode(gfx::ReplayMode::Android);ReplayDeviceAction(ctx,w,(std::string(std::getenv("GFXRECON_GUI_GLES_SERIAL"))+" (device)").c_str(),false);
            w.Open(std::getenv("GFXRECON_GUI_SHARED_VK_CAPTURE"));WaitForWorkspace(ctx,w);const auto capture=w.CurrentCapture();IM_CHECK(capture&&!capture->IsGles());
            const auto call = std::stoull(std::getenv("GFXRECON_GUI_SHARED_VK_CALL"));
            size_t selected=0;for(;selected<capture->executions.size();++selected)if(capture->events[capture->executions[selected].event].block==call)break;IM_CHECK(selected<capture->executions.size());
            w.SelectExecution(selected,true);WaitForWorkspace(ctx,w);ImGui::SetWindowFocus("Pipeline");ctx->Yield(4);ctx->SetRef("//Pipeline");ctx->ItemClick("**/FS");ReviewScreenshot(ctx,"shared-vulkan-fragment-pipeline");
            ctx->ItemClick("**/View shader");WaitForWorkspace(ctx,w);ctx->SetRef("//Shader");ctx->Yield(4);IM_CHECK(w.Editor().GetText().find("#version 450")!=std::string::npos);IM_CHECK(w.Editor().IsReadOnly());
            IM_CHECK(VisibleUiText(ctx).find("Module ")!=std::string::npos);ReviewScreenshot(ctx,"shared-vulkan-fragment-source");
            ctx->ItemInputValue("##shader-search","uniform");ctx->ItemClick("Find next");IM_CHECK(w.Editor().GetSelectedText()=="uniform");
        };
    }
    if(std::getenv("GFXRECON_GUI_GLES_SSO_FIXTURE")&&std::getenv("GFXRECON_GUI_GLES_SERIAL")){
        t=IM_REGISTER_TEST(engine,"gles","real GLES separate program pipeline inspection");t->UserData=app;
        t->TestFunc=[](ImGuiTestContext* ctx){
            auto& w=static_cast<App*>(ctx->Test->UserData)->Workspace();w.SetReplayMode(gfx::ReplayMode::Android);
            ctx->SetRef("//Events");ctx->ItemClick("##event-replay-device");WaitForWorkspace(ctx,w);ctx->SetRef("//Replay device");ctx->ItemClick((std::string(std::getenv("GFXRECON_GUI_GLES_SERIAL"))+" (device)").c_str());ctx->ItemClick("Close");
            w.Open(std::getenv("GFXRECON_GUI_GLES_SSO_FIXTURE"));WaitForWorkspace(ctx,w);w.SelectExecution(0,true);WaitForWorkspace(ctx,w);
            const auto& program=w.GlesState().at("program");IM_CHECK(program.at("binding_kind")=="program_pipeline");IM_CHECK(program.at("replay_program")==0);
            IM_CHECK(program.at("stage_programs").at("vertex")!=program.at("stage_programs").at("fragment"));IM_CHECK(program.at("attributes").size()==4);IM_CHECK(w.GlesState().at("textures").size()==4);
            ImGui::SetWindowFocus("Pipeline");ctx->Yield(3);ctx->SetRef("//Pipeline");ctx->ItemClick("**/VS");ctx->ItemClick("**/View shader");ctx->Yield(3);
            IM_CHECK(w.Editor().GetText().find("gl_Position")!=std::string::npos);IM_CHECK(w.Editor().IsReadOnly());ReviewScreenshot(ctx,"gles-separate-vertex-source");
            ctx->SetRef("//Shader");IM_CHECK(ComboDiscovered(ctx,"##shader-stage","fragment"));ctx->Yield(3);IM_CHECK(w.Editor().GetText().find("u_volume")!=std::string::npos);IM_CHECK(w.Editor().IsReadOnly());
            IM_CHECK(ComboDiscovered(ctx,"##representation","Program interface"));ctx->Yield(5);IM_CHECK(w.Editor().GetText().find("uniforms")!=std::string::npos);
            ImGui::SetWindowFocus("Pipeline");ctx->Yield(3);ctx->SetRef("//Pipeline");ctx->ItemClick("**/VTX");ctx->ItemClick("**/Mesh");IM_CHECK(WaitForCondition(ctx,[&]{return !w.Busy()&&w.Mesh().InputVertexCount()==6;},15));ReviewScreenshot(ctx,"gles-separate-pipeline-mesh");
            ImGui::SetWindowFocus("Pipeline");ctx->Yield(3);ctx->SetRef("//Pipeline");ctx->ItemClick("**/FB");ctx->ItemClick("**/COLOR 0");IM_CHECK(w.SelectedImage().Width()==256&&w.SelectedImage().Height()==128);
        };
    }
    if(std::getenv("GFXRECON_GUI_GLES_MULTI_FIXTURE")&&std::getenv("GFXRECON_GUI_GLES_SERIAL")){
        t=IM_REGISTER_TEST(engine,"gles","real GLES subdraw prefixes and aggregate restore");t->UserData=app;
        t->TestFunc=[](ImGuiTestContext* ctx){
            auto& w=static_cast<App*>(ctx->Test->UserData)->Workspace();w.SetReplayMode(gfx::ReplayMode::Android);
            ctx->SetRef("//Events");ctx->ItemClick("##event-replay-device");WaitForWorkspace(ctx,w);ctx->SetRef("//Replay device");ctx->ItemClick((std::string(std::getenv("GFXRECON_GUI_GLES_SERIAL"))+" (device)").c_str());ctx->ItemClick("Close");
            w.Open(std::getenv("GFXRECON_GUI_GLES_MULTI_FIXTURE"));WaitForWorkspace(ctx,w);const auto capture=w.CurrentCapture();size_t execution=0;
            for(;execution<capture->executions.size();++execution)if(capture->events[capture->executions[execution].event].name.find("MultiDraw")!=std::string::npos)break;
            IM_CHECK(execution<capture->executions.size());w.SelectExecution(execution,true);WaitForWorkspace(ctx,w);
            IM_CHECK(w.GlesState().at("subdraws").at("count")==2);IM_CHECK(w.GlesState().at("subdraws").at("parameters")[1].at("parameters").at("first")==3);
            std::vector<std::array<unsigned char,4>> all;const int width=w.BaselineImage().Width(),height=w.BaselineImage().Height();IM_CHECK(width==256&&height==128);
            for(int y=0;y<height;++y)for(int x=0;x<width;++x)all.push_back(w.BaselineImage().Pixel(x,y));
            auto choose=[&](int ordinal){
                ImGui::SetWindowFocus("Image");ctx->Yield(3);ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window);ctx->ItemClick("##indirect-subdraw");ctx->Yield(2);
                ImGuiTestItemList items;ctx->GatherItems(&items,"//$FOCUSED",-1);bool selected=false;const auto tag="###subdraw-"+std::to_string(ordinal),prefix="Draw "+std::to_string(ordinal)+" |";
                for(const auto& item:items){const std::string label=item.DebugLabel;if((ordinal<0&&label.rfind("All ",0)==0)||(ordinal>=0&&(label.find(tag)!=std::string::npos||label.rfind(prefix,0)==0))){ctx->ItemClick(item.ID);selected=true;break;}}
                IM_CHECK(selected);WaitForWorkspace(ctx,w);IM_CHECK(w.GlesState().at("subdraws").at("selected")==ordinal);
            };
            auto changed=[&]{size_t n=0;for(int y=0;y<height;++y)for(int x=0;x<width;++x)n+=w.BaselineImage().Pixel(x,y)!=all[size_t(y)*width+x];return n;};
            choose(0);IM_CHECK(changed()>100);IM_CHECK(w.GlesState().at("mesh").at("first")==0);ReviewScreenshot(ctx,"gles-subdraw-0");
            choose(1);IM_CHECK(changed()==0);IM_CHECK(w.GlesState().at("mesh").at("first")==3);ReviewScreenshot(ctx,"gles-subdraw-1");
            choose(-1);IM_CHECK(changed()==0);ReviewScreenshot(ctx,"gles-subdraw-all");
            choose(0);IM_CHECK(changed()>100);IM_CHECK(w.Status().find("cached")!=std::string::npos);
        };
    }
    if(std::getenv("GFXRECON_GUI_GLES_TEXTURE_FIXTURE")&&std::getenv("GFXRECON_GUI_GLES_SERIAL")){
        t=IM_REGISTER_TEST(engine,"gles","real GLES texture subresources and instanced mesh");t->UserData=app;
        t->TestFunc=[](ImGuiTestContext* ctx){
            auto& w=static_cast<App*>(ctx->Test->UserData)->Workspace();w.SetReplayMode(gfx::ReplayMode::Android);
            ctx->SetRef("//Events");ctx->ItemClick("##event-replay-device");WaitForWorkspace(ctx,w);ctx->SetRef("//Replay device");
            ctx->ItemClick((std::string(std::getenv("GFXRECON_GUI_GLES_SERIAL"))+" (device)").c_str());ctx->ItemClick("Close");
            w.Open(std::getenv("GFXRECON_GUI_GLES_TEXTURE_FIXTURE"));WaitForWorkspace(ctx,w);w.SelectExecution(0,true);WaitForWorkspace(ctx,w);
            IM_CHECK(w.GlesState().at("mesh").at("instance_count")==2);IM_CHECK(w.GlesState().at("mesh").at("count")==6);
            const auto firstCall=w.GlesState().at("call");
            auto open=[&](const char* uniform){
                const auto& resources=w.Resources();const auto found=std::find_if(resources.begin(),resources.end(),[&](const auto& resource){return resource.metadata.value("uniform",std::string{})==uniform;});
                IM_CHECK(found!=resources.end());w.OpenImageForTests(*found);ImGui::SetWindowFocus("Image");ctx->Yield(5);
                ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window);
            };
            auto pixel=[&](int width,int height,int r,int g,int b){
                WaitForWorkspace(ctx,w);IM_CHECK(w.SelectedImage().Width()==width&&w.SelectedImage().Height()==height);
                const auto p=w.SelectedImage().Pixel(0,0);IM_CHECK(p[0]==r&&p[1]==g&&p[2]==b);
                ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window);
            };
            open("u_mip");pixel(8,4,30,180,40);
            IM_CHECK(ComboDiscovered(ctx,"##image-mip","Mip 0"));pixel(16,8,180,20,40);
            IM_CHECK(ComboDiscovered(ctx,"##image-mip","Mip 2"));pixel(4,2,30,20,205);
            IM_CHECK(ComboDiscovered(ctx,"##image-mip","Mip 0"));pixel(16,8,180,20,40);ReviewScreenshot(ctx,"gles-input-real-mip0");
            open("u_atlas");pixel(16,8,20,40,60);IM_CHECK(ComboDiscovered(ctx,"##image-arrayLayer","Layer 1"));pixel(16,8,110,40,60);
            IM_CHECK(ComboDiscovered(ctx,"##image-mip","Mip 2"));pixel(4,2,110,160,60);ReviewScreenshot(ctx,"gles-array-layer1-mip2");
            open("u_cube");pixel(8,8,255,0,0);IM_CHECK(ComboDiscovered(ctx,"##image-cubeFace","Face 4"));pixel(8,8,255,0,255);
            IM_CHECK(ComboDiscovered(ctx,"##image-mip","Mip 2"));pixel(2,2,135,0,135);ReviewScreenshot(ctx,"gles-cube-face4-mip2");
            open("u_volume");pixel(8,4,30,50,70);IM_CHECK(ComboDiscovered(ctx,"##image-depth","Slice 3"));pixel(8,4,150,50,70);
            IM_CHECK(ComboDiscovered(ctx,"##image-mip","Mip 2"));pixel(2,1,30,150,70);ReviewScreenshot(ctx,"gles-volume-real-mip2");
            ImGui::SetWindowFocus("Pipeline");ctx->Yield(3);ctx->SetRef("//Pipeline");ctx->ItemClick("**/VTX");ctx->ItemClick("**/Mesh");
            IM_CHECK(WaitForCondition(ctx,[&]{return !w.Busy()&&w.Mesh().InputVertexCount()==6;},15));
            ctx->SetRef("//Mesh");ctx->ItemClick("Fetch post-VS");WaitForWorkspace(ctx,w);ImGui::SetWindowFocus("Pipeline");ctx->Yield(3);ctx->SetRef("//Pipeline");ctx->ItemClick("**/VTX");ctx->ItemClick("**/Mesh");
            IM_CHECK(WaitForCondition(ctx,[&]{return !w.Busy()&&w.Mesh().ScreenVertexCount()==6;},15));
            const auto zero=w.Mesh().ScreenVertex(0);IM_CHECK(std::abs(zero[0]+.693f)<.00002f);
            ctx->SetRef("//Mesh");ctx->ItemInputValue("Instance",1);WaitForWorkspace(ctx,w);
            IM_CHECK(WaitForCondition(ctx,[&]{return !w.Busy()&&w.Mesh().ScreenVertexCount()==6&&std::abs(w.Mesh().ScreenVertex(0)[0]+.117f)<.00002f;},15));ReviewScreenshot(ctx,"gles-instanced-device-postvs-1");
            // A view request must not repaint the next selected draw after it is superseded.
            open("u_volume");IM_CHECK(ComboDiscovered(ctx,"##image-depth","Slice 2"));w.SelectExecution(1,true);WaitForWorkspace(ctx,w);
            IM_CHECK(w.DisplayedExecution()==1&&w.GlesState().at("call")!=firstCall);IM_CHECK(!w.Busy());
        };
    }

    if(std::getenv("GFXRECON_GUI_GLES_COMPILER_TRACE")&&std::getenv("GFXRECON_GUI_GLES_SERIAL")){
        t=IM_REGISTER_TEST(engine,"gles","real GLES compiler cancellation binary reuse and source UI");t->UserData=app;
        t->TestFunc=[](ImGuiTestContext* ctx){
            auto& w=static_cast<App*>(ctx->Test->UserData)->Workspace();w.SetReplayMode(gfx::ReplayMode::Android);
            ReplayDeviceAction(ctx,w,(std::string(std::getenv("GFXRECON_GUI_GLES_SERIAL"))+" (device)").c_str(),false);
            const gfx::AdbConnection adb{w.ConfiguredTools().at("adb"),std::getenv("GFXRECON_GUI_GLES_SERIAL")};
            w.Open(std::getenv("GFXRECON_GUI_GLES_COMPILER_TRACE"));
            if(std::getenv("GFXRECON_GUI_GLES_COMPILER_CANCEL")){
                IM_CHECK(WaitForCondition(ctx,[&]{return w.CurrentCapture()&&w.CurrentCapture()->IsGles();},45));
                const auto package=w.CurrentCapture()->header.value("replay_package",std::string{});
                IM_CHECK(!package.empty());
                const auto runs="/data/data/"+package+"/files/gfxrecon-gles-replay-v1/runs";
                std::vector<std::string> pids;
                const auto cache="/data/data/"+package+"/files/gfxrecon-gles-replay-v1/program-cache";
                const auto query="ready=; for j in "+gfx::QuoteAndroidArgument(cache)+"/*/*.json; do k=${j##*/}; k=${k%.json}; test ${#k} -eq 64 && ready=1 && break; done; test \"$ready\" = 1 || exit 0; for f in "+gfx::QuoteAndroidArgument(runs)+"/*/pid "+gfx::QuoteAndroidArgument(runs)+"/*/compiler-worker-*.pid; do test -f \"$f\" || continue; p=$(cat \"$f\"); case \"$p\" in ''|*[!0-9]*) continue;; esac; kill -0 \"$p\" 2>/dev/null && echo \"$p\"; done";
                IM_CHECK(WaitForCondition(ctx,[&]{if(!w.Busy())return false;const auto found=adb.TryShell({"run-as",package,"sh","-c",query});pids.clear();std::istringstream input(found.output);std::string pid;while(input>>pid)if(pid.find_first_not_of("0123456789")==std::string::npos)pids.push_back(pid);return pids.size()==9;},45));
                ctx->LogInfo("Observed coordinator plus %u isolated compiler workers",unsigned(pids.size()-1));const auto started=std::chrono::steady_clock::now();w.CancelJob();
                IM_CHECK(WaitForCondition(ctx,[&]{return !w.Busy()&&!w.HasPendingWork();},15));
                IM_CHECK(std::chrono::steady_clock::now()-started<std::chrono::seconds(15));
                IM_CHECK(WaitForCondition(ctx,[&]{for(const auto& pid:pids)if(adb.TryShell({"run-as",package,"kill","-0",pid}).Success())return false;return true;},10));
            }else WaitForWorkspace(ctx,w);
            IM_CHECK(w.CurrentCapture()&&w.CurrentCapture()->IsGles());w.SelectExecution(0,true);WaitForWorkspace(ctx,w);IM_CHECK(w.GlesState().at("program").at("source_available")==true);
            IM_CHECK(!w.Resources().empty());const auto directory=w.Resources().front().file.parent_path();std::ifstream reportFile(directory/"program-cache.json");const auto report=gfx::Json::parse(reportFile);
            IM_CHECK(report.at("complete")==true);IM_CHECK(report.at("binary_loads").get<unsigned>()>0);IM_CHECK(report.at("skipped_compile_calls").get<unsigned>()>0);
            if(const auto* reference=std::getenv("GFXRECON_GUI_GLES_COMPILER_REFERENCE")){const auto image=gfx::LoadImage(reference);IM_CHECK(w.BaselineImage().Width()==image.width&&w.BaselineImage().Height()==image.height);size_t changed=0;
                for(uint32_t y=0;y<image.height;++y)for(uint32_t x=0;x<image.width;++x){const auto pixel=w.BaselineImage().Pixel(x,y);for(unsigned c=0;c<3;++c)changed+=pixel[c]!=image.rgba[(size_t(y)*image.width+x)*4+c];}IM_CHECK(changed==0);
            }
            ImGui::SetWindowFocus("Pipeline");ctx->Yield(3);ctx->SetRef("//Pipeline");ctx->ItemClick("**/FS");ctx->ItemClick("**/View shader");ctx->Yield(4);ctx->SetRef("//Shader");
            IM_CHECK(w.Editor().GetText().find("#version")!=std::string::npos);ReviewScreenshot(ctx,"gles-prepared-binary-retains-glsl");
            if(std::getenv("GFXRECON_GUI_GLES_COMPILER_REOPEN")){
                w.Open(std::getenv("GFXRECON_GUI_GLES_COMPILER_TRACE"));WaitForWorkspace(ctx,w);
                w.Open(std::getenv("GFXRECON_GUI_GLES_COMPILER_TRACE"));WaitForWorkspace(ctx,w);
                IM_CHECK(w.Status().find("Loaded cached replay of frame 1")!=std::string::npos);
                w.SelectExecution(0,true);WaitForWorkspace(ctx,w);IM_CHECK(w.Status().find("Loaded cached replay of draw")!=std::string::npos);IM_CHECK(w.Status().find("Warmed")==std::string::npos);
            }
        };
    }
    if (std::getenv("GFXRECON_GUI_RDC_FIXTURE") &&
        std::getenv("GFXRECON_GUI_GLES_SERIAL")) {
        t = IM_REGISTER_TEST(engine, "gles", "converted bare GLES traces automatically replay on Android");
        t->UserData = app;
        t->TestFunc = [](ImGuiTestContext* ctx) {
            auto& w = static_cast<App*>(ctx->Test->UserData)->Workspace();
            const std::string serial = std::getenv("GFXRECON_GUI_GLES_SERIAL");
            ReplayDeviceAction(ctx, w, (serial + " (device)").c_str(), false);
            w.SetReplayMode(gfx::ReplayMode::Automatic);
            w.Open(std::getenv("GFXRECON_GUI_RDC_FIXTURE"));
            IM_CHECK(WaitForCondition(ctx, [&] { return !w.Busy() && !w.HasPendingWork() && w.CurrentCapture() &&
                                                        w.BaselineImage().Width() > 0; }, 90));
            const auto capture = w.CurrentCapture();
            IM_CHECK(capture->IsGles() && capture->frames == 1 && !capture->header.contains("replay_package"));
            IM_CHECK(w.ReplayDeviceLabel().find("Android " + serial) != std::string::npos);
            IM_CHECK_EQ(capture->executions.size(), 17u);
            w.SelectExecution(0, true);
            WaitForWorkspace(ctx, w);
            IM_CHECK(!w.GlesState().empty());
            const auto& program = w.GlesState().at("program");
            IM_CHECK(program.value("source_available", false));
            for (const auto& stage : program.at("stages"))
                IM_CHECK(!stage.value("source", std::string{}).empty());
            bool output = false;
            for (const auto& resource : w.Resources()) output |= resource.metadata.value("category", "") == "output";
            IM_CHECK(output);
            ImGui::SetWindowFocus("Pipeline");
            ctx->Yield(3);
            ctx->SetRef("//Pipeline");
            ctx->ItemClick("**/VTX");
            ctx->ItemClick("**/Mesh");
            IM_CHECK(WaitForCondition(ctx, [&] { return !w.Busy() && w.Mesh().InputVertexCount() > 0; }, 30));
        };
    }
    if(std::getenv("GFXRECON_GUI_GLES_REFERENCE_TRACE")&&std::getenv("GFXRECON_GUI_GLES_REFERENCE_CALL")&&std::getenv("GFXRECON_GUI_GLES_SERIAL")){
        t=IM_REGISTER_TEST(engine,"gles","reference frame and retained GLSL inspection");t->UserData=app;
        t->TestFunc=[](ImGuiTestContext* ctx){
            auto& w=static_cast<App*>(ctx->Test->UserData)->Workspace();w.SetReplayMode(gfx::ReplayMode::Android);ReplayDeviceAction(ctx,w,(std::string(std::getenv("GFXRECON_GUI_GLES_SERIAL"))+" (device)").c_str(),false);
            w.Open(std::getenv("GFXRECON_GUI_GLES_REFERENCE_TRACE"));IM_CHECK(WaitForCondition(ctx,[&]{return !w.Busy()&&!w.HasPendingWork()&&w.CurrentCapture()&&w.BaselineImage().Width()>0;},240));
            if(const auto* reference=std::getenv("GFXRECON_GUI_GLES_REFERENCE_IMAGE")){const auto image=gfx::LoadImage(reference);IM_CHECK(w.BaselineImage().Width()==image.width&&w.BaselineImage().Height()==image.height);size_t changed=0;
                for(uint32_t y=0;y<image.height;++y)for(uint32_t x=0;x<image.width;++x){const auto p=w.BaselineImage().Pixel(x,y);for(unsigned c=0;c<3;++c)changed+=p[c]!=image.rgba[(size_t(y)*image.width+x)*4+c];}IM_CHECK(changed==0);
            }
            ReviewScreenshot(ctx,"capture-demo-frame-ground-truth");const auto capture=w.CurrentCapture();size_t selected=0;
            const auto call=std::stoull(std::getenv("GFXRECON_GUI_GLES_REFERENCE_CALL"));for(;selected<capture->executions.size();++selected)if(capture->ReadEvent(capture->executions[selected].event).at("function").at("call_no")==call)break;IM_CHECK(selected<capture->executions.size());w.SelectExecution(selected,true);WaitForWorkspace(ctx,w);
            const auto& program=w.GlesState().at("program");IM_CHECK(program.at("source_available")==true);bool retained=false;
            for(const auto& stage:program.at("stages")){IM_CHECK(!stage.value("source",std::string{}).empty());retained|=stage.value("source_origin",std::string{})=="recorded_compile_snapshot";}IM_CHECK(retained);IM_CHECK(!w.Resources().empty());
            if(std::getenv("GFXRECON_GUI_GLES_POSTVS")){
                ImGui::SetWindowFocus("Pipeline");ctx->Yield(3);ctx->SetRef("//Pipeline");ctx->ItemClick("**/VTX");ctx->ItemClick("**/Mesh");
                IM_CHECK(WaitForCondition(ctx,[&]{return !w.Busy()&&w.Mesh().InputVertexCount()>0;},30));
                IM_CHECK_EQ(w.Mesh().ScreenVertexCount(),0u);
                ctx->SetRef("//Mesh");IM_CHECK(ComboDiscovered(ctx,"##mesh-space","Screen (post-VS)"));
                IM_CHECK(ImGui::GetTopMostPopupModal()==nullptr);
                IM_CHECK(WaitForCondition(ctx,[&]{return !w.Busy()&&w.Mesh().ScreenVertexCount()>0;},90));
                IM_CHECK(w.Mesh().ScreenSpaceSelected());
                IM_CHECK(w.GlesState().at("mesh").at("post_vs").at("requested")==true);
                IM_CHECK(ImGui::GetTopMostPopupModal()==nullptr);
                ReviewScreenshot(ctx,"capture-demo-mesh-screen");
                ctx->SetRef("//Mesh");IM_CHECK(ComboDiscovered(ctx,"##mesh-space","Local (input)"));
                IM_CHECK(!w.Mesh().ScreenSpaceSelected()&&!w.Busy());
            }
            ImGui::SetWindowFocus("Pipeline");ctx->Yield(3);ctx->SetRef("//Pipeline");ctx->ItemClick("**/FS");ReviewScreenshot(ctx,"capture-demo-gameplay-pipeline");ctx->ItemClick("**/View shader");ctx->Yield(4);ctx->SetRef("//Shader");IM_CHECK(w.Editor().GetText().find("#version")!=std::string::npos);ReviewScreenshot(ctx,"capture-demo-gameplay-recorded-glsl");
        };
    }
    if(std::getenv("GFXRECON_GUI_GLES_PIPELINE")&&std::getenv("GFXRECON_GUI_GLES_SERIAL")&&std::getenv("GFXRECON_GUI_GLES_SOURCE_FIXTURE")){
        t=IM_REGISTER_TEST(engine,"gles","real GLES pipeline and shader inspection");t->UserData=app;
        t->TestFunc=[](ImGuiTestContext* ctx){
            auto& w=static_cast<App*>(ctx->Test->UserData)->Workspace();w.SetReplayMode(gfx::ReplayMode::Android);
            ctx->SetRef("//Events");ctx->ItemClick("##event-replay-device");WaitForWorkspace(ctx,w);
            ctx->SetRef("//Replay device");ctx->ItemClick((std::string(std::getenv("GFXRECON_GUI_GLES_SERIAL"))+" (device)").c_str());ctx->ItemClick("Close");
            w.Open(std::getenv("GFXRECON_GUI_GLES_SOURCE_FIXTURE"));WaitForWorkspace(ctx,w);w.SelectExecution(0,true);
            IM_CHECK(WaitForCondition(ctx,[&]{return !w.Busy()&&!w.HasPendingWork()&&!w.GlesState().empty();},60));
            IM_CHECK(w.GlesState().at("program").at("source_available")==true);
            ImGui::SetWindowFocus("Pipeline");ctx->Yield(3);ctx->SetRef("//Pipeline");ctx->ItemClick("**/VS");ctx->ItemClick("**/View shader");ctx->Yield(3);
            IM_CHECK(w.Editor().GetText().find("a_position")!=std::string::npos);IM_CHECK(w.Editor().GetText().find("gl_Position")!=std::string::npos);
            ReviewScreenshot(ctx,"gles-recorded-vertex-source");
            ImGui::SetWindowFocus("Pipeline");ctx->Yield(3);ctx->SetRef("//Pipeline");ctx->ItemClick("**/VTX");ctx->ItemClick("**/Mesh");
            IM_CHECK(WaitForCondition(ctx,[&]{return !w.Busy()&&w.Mesh().InputVertexCount()==3;},15));ReviewScreenshot(ctx,"gles-fixture-input-mesh");
            if(std::getenv("GFXRECON_GUI_GLES_POSTVS")){
                ctx->SetRef("//Mesh");ctx->ItemClick("Fetch post-VS");WaitForWorkspace(ctx,w);
                ImGui::SetWindowFocus("Pipeline");ctx->Yield(3);ctx->SetRef("//Pipeline");ctx->ItemClick("**/VTX");ctx->ItemClick("**/Mesh");
                IM_CHECK(WaitForCondition(ctx,[&]{return !w.Busy()&&w.Mesh().ScreenVertexCount()==3;},15));
                const auto& program=w.GlesState().at("program");float phase=0;
                for(const auto& uniform:program.at("uniforms"))if(uniform.at("name")=="u_phase")phase=uniform.at("first_element_values").at(0).get<float>();
                const auto position=w.Mesh().ScreenVertex(0);IM_CHECK(std::abs(position[0]+.6f)<.00001f);IM_CHECK(std::abs(position[1]-(-.45f+.08f*std::sin(phase-2.4f)))<.00002f);
                ctx->SetRef("//Mesh");IM_CHECK(ComboDiscovered(ctx,"##mesh-space","Screen (post-VS)"));ReviewScreenshot(ctx,"gles-fixture-device-postvs");
            }

            if(std::getenv("GFXRECON_GUI_GLES_SHADER_EDIT")){
                const auto baseline=w.BaselineImage().Pixel(1232,600);
                ImGui::SetWindowFocus("Pipeline");ctx->Yield(3);ctx->SetRef("//Pipeline");ctx->ItemClick("**/FS");ctx->ItemClick("**/View shader");ctx->Yield(3);ctx->SetRef("//Shader");
                const auto original=w.Editor().GetText();ctx->ItemClick("Edit");ctx->Yield(2);ImGuiWindow* sourceWindow=nullptr;
                for(auto* window:GImGui->Windows)if(window->Active&&std::string(window->Name).rfind("Shader/source-editor",0)==0)sourceWindow=window;
                IM_CHECK(sourceWindow);ctx->MouseMoveToPos(sourceWindow->InnerRect.GetCenter());ctx->MouseClick();ctx->KeyPress(kShortcutModifier|ImGuiKey_A);
                ctx->KeyChars("precision mediump float; void main(){gl_FragColor=vec4(0.0,1.0,0.0,1.0);}");ctx->Yield(3);
                ctx->ItemClick("Compile");WaitForWorkspace(ctx,w);IM_CHECK(w.BaselineImage().Pixel(1232,600)==baseline);
                ctx->SetRef("//Shader");ctx->ItemClick("Apply");WaitForWorkspace(ctx,w);IM_CHECK(w.GlesState().at("shader_override").at("success")==true);
                IM_CHECK(w.GlesState().at("effective_program").at("replay_program")!=w.GlesState().at("program").at("replay_program"));
                bool retainedColor=false;for(const auto& uniform:w.GlesState().at("effective_program").at("uniforms"))retainedColor|=uniform.at("name")=="u_color";
                IM_CHECK(!retainedColor);
                const auto green=w.BaselineImage().Pixel(1232,600);IM_CHECK(green[1]>240&&green[0]<10&&green[2]<10);IM_CHECK(green!=baseline);ReviewScreenshot(ctx,"gles-applied-fragment-edit");
                ImGui::SetWindowFocus("Shader");ctx->Yield(3);ctx->SetRef("//Shader");ctx->ItemClick("Reset shader");WaitForWorkspace(ctx,w);
                IM_CHECK(w.BaselineImage().Pixel(1232,600)==baseline);IM_CHECK(!w.GlesState().contains("shader_override"));IM_CHECK(w.Editor().GetText()==original);
            }

        };
    }

    if(std::getenv("GFXRECON_GUI_GLES_DEPTH_CALL")&&std::getenv("GFXRECON_GUI_GLES_COLOR_CALL")&&std::getenv("GFXRECON_GUI_GLES_CAPTURE")&&std::getenv("GFXRECON_GUI_GLES_SERIAL")){
        t=IM_REGISTER_TEST(engine,"gles","real GLES color and depth attachments");t->UserData=app;
        t->TestFunc=[](ImGuiTestContext* ctx){
            auto& w=static_cast<App*>(ctx->Test->UserData)->Workspace();w.SetReplayMode(gfx::ReplayMode::Android);
            ctx->SetRef("//Events");ctx->ItemClick("##event-replay-device");WaitForWorkspace(ctx,w);
            ctx->SetRef("//Replay device");ctx->ItemClick((std::string(std::getenv("GFXRECON_GUI_GLES_SERIAL"))+" (device)").c_str());ctx->ItemClick("Close");
            w.Open(std::getenv("GFXRECON_GUI_GLES_CAPTURE"));WaitForWorkspace(ctx,w);const auto capture=w.CurrentCapture();IM_CHECK(capture&&capture->IsGles());
            const auto depthCall = std::stoull(std::getenv("GFXRECON_GUI_GLES_DEPTH_CALL"));
            const auto colorCall = std::stoull(std::getenv("GFXRECON_GUI_GLES_COLOR_CALL"));
            for(const auto native:{depthCall,colorCall}){
                size_t execution=0;for(;execution<capture->executions.size();++execution)if(capture->ReadEvent(capture->executions[execution].event).at("function").at("call_no")==native)break;
                IM_CHECK(execution<capture->executions.size());w.SelectFrame(capture->executions[execution].frame,false);w.SelectExecution(execution,true);
                IM_CHECK(WaitForCondition(ctx,[&]{return !w.Busy()&&!w.HasPendingWork()&&w.DisplayedExecution()==int(execution);},240));
                IM_CHECK(w.ExecutionState(execution)==gfx::PanelState::Success);
                size_t inputs=0,outputs=0;const gfx::ResourceArtifact* depth=nullptr;
                for(const auto& asset:w.Resources()){
                    if(asset.metadata.value("category","")=="input")++inputs;
                    if(asset.metadata.value("category","")=="output"){++outputs;if(asset.metadata.value("aspect","")=="DEPTH")depth=&asset;}
                }
                ctx->LogInfo("Native call %llu: %zu input textures, %zu outputs",static_cast<unsigned long long>(native),inputs,outputs);IM_CHECK(inputs>0&&outputs>0);
                if(native==depthCall){IM_CHECK(depth!=nullptr);w.OpenImageForTests(*depth);IM_CHECK(WaitForCondition(ctx,[&]{return w.SelectedImage().HasDepthValues();},10));ctx->SetRef("//Image");ctx->ItemClick("**/Auto");}
                else{
                    const auto output=std::find_if(w.Resources().begin(),w.Resources().end(),[](const auto& a){return a.metadata.value("category",std::string{})=="output";});
                    IM_CHECK(output!=w.Resources().end());w.OpenImageForTests(*output);IM_CHECK(WaitForCondition(ctx,[&]{return w.SelectedImage().Width()==w.BaselineImage().Width();},10));
                    IM_CHECK(w.SelectedImage().DisplayPixel(800,400)==w.BaselineImage().DisplayPixel(800,400));
                }
                ctx->SetRef("//Image");ctx->ItemClick("**/Outputs");ReviewScreenshot(ctx,native==depthCall?"gles-depth-outputs":"gles-color-outputs");
                ctx->ItemClick("**/Inputs");ReviewScreenshot(ctx,native==depthCall?"gles-depth-inputs":"gles-color-inputs");
                const auto text=VisibleUiText(ctx);IM_CHECK(text.find("FBO 0 / Program")==std::string::npos&&text.find(" / Frame 7566")==std::string::npos);
            }
        };
    }

    if(std::getenv("GFXRECON_GUI_GLES_LAUNCH_PACKAGE")&&std::getenv("GFXRECON_GUI_GLES_SERIAL")&&std::getenv("GFXRECON_GUI_GLES_CONTROL")){
        t=IM_REGISTER_TEST(engine,"gles","real Android replayable capture");t->UserData=app;
        t->TestFunc=[](ImGuiTestContext* ctx){
            auto& w=static_cast<App*>(ctx->Test->UserData)->Workspace();
            const auto control=std::filesystem::u8path(std::getenv("GFXRECON_GUI_GLES_CONTROL"));
            w.RequestCapture();ctx->Yield(4);WaitForWorkspace(ctx,w);
            CaptureTargetAction(ctx,w,std::getenv("GFXRECON_GUI_GLES_SERIAL"));
            ctx->ComboClick("##capture-api/OpenGL ES (apitrace)");
            ctx->ItemInputValue("##capture-package",std::getenv("GFXRECON_GUI_GLES_LAUNCH_PACKAGE"));
            ctx->ComboClick("##capture-timing/N frames (on-demand)");
            ctx->ItemInputValue("##capture-frames",2);
            IM_CHECK(!ctx->ItemExists("Trace disk limit (MiB)"));
            IM_CHECK(!ctx->ItemExists("Retain GLSL shader sources"));
            ctx->ItemClick("Advanced capture options");
            ctx->ItemCheck("Replayable capture (full startup history)");
            IM_CHECK(ctx->ItemExists("Retain GLSL shader sources"));
            IM_CHECK(ctx->ItemExists("Trace disk limit (MiB)"));
            IM_CHECK(ctx->ItemExists("Time from launch (seconds)"));
            IM_CHECK(!ctx->ItemExists("Custom history limits"));
            ReviewScreenshot(ctx,"capture-gles-history-options");
            ctx->ItemClick("Advanced capture options");
            ctx->ItemClick("Launch");WaitForWorkspace(ctx,w);
            IM_CHECK(w.CaptureSessionActive());
            gfx::AtomicJson(control/"launched.json",{{"session_root",w.ActiveCaptureSession().u8string()}});
            // External visual confirmation, never a fixed wait presented as scene acceptance.
            IM_CHECK(WaitForCondition(ctx,[&]{return std::filesystem::is_regular_file(control/"trigger");},300));
            ctx->SetRef("//Capture application");ctx->ItemClick("Capture");WaitForWorkspace(ctx,w);
            const auto state=w.LiveState();IM_CHECK(state&&!state->captures.empty());const auto trace=state->captures.back();
            gfx::AtomicJson(control/"captured.json",{{"trace",trace.u8string()}});
            ctx->ItemClick("End session");ctx->SetRef("//End session");ctx->ItemClick("End session and close app");WaitForWorkspace(ctx,w);
            IM_CHECK(!w.CaptureSessionActive());CloseCaptureControls(ctx);
            w.SetReplayMode(gfx::ReplayMode::Android);w.Open(trace.u8string());WaitForWorkspace(ctx,w);
            IM_CHECK(w.CurrentCapture()&&w.CurrentCapture()->frames==2);
            IM_CHECK(w.BaselineImage().Width()>0&&w.LastReplayTarget().find("Owned Android EGL replay")!=std::string::npos);
            ReviewScreenshot(ctx,"gles-new-capture-replay");
            gfx::AtomicJson(control/"replayed.json",{{"trace",trace.u8string()},{"status",w.Status()}});
        };
    }

    // Explicit real-device acceptance, using the production workspace services.
    // The caller supplies a visually confirmed trace and two native draw IDs.
    if(std::getenv("GFXRECON_GUI_GLES_CAPTURE")&&std::getenv("GFXRECON_GUI_GLES_CALLS")&&std::getenv("GFXRECON_GUI_GLES_SERIAL")){
        t=IM_REGISTER_TEST(engine,"gles","real Android selected draws");t->UserData=app;
        t->TestFunc=[](ImGuiTestContext* ctx){
            auto& w=static_cast<App*>(ctx->Test->UserData)->Workspace();
            w.SetReplayMode(gfx::ReplayMode::Android);
            ctx->SetRef("//Events");ctx->ItemClick("##event-replay-device");WaitForWorkspace(ctx,w);
            ctx->SetRef("//Replay device");ctx->ItemClick((std::string(std::getenv("GFXRECON_GUI_GLES_SERIAL"))+" (device)").c_str());ctx->ItemClick("Close");
            w.Open(std::getenv("GFXRECON_GUI_GLES_CAPTURE"));WaitForWorkspace(ctx,w);
            IM_CHECK(w.CurrentCapture()!=nullptr&&w.CurrentCapture()->IsGles());
            const auto capture=w.CurrentCapture();
            std::string calls=std::getenv("GFXRECON_GUI_GLES_CALLS");const auto comma=calls.find(',');IM_CHECK(comma!=std::string::npos);
            const std::vector<uint64_t> native{std::stoull(calls.substr(0,comma)),std::stoull(calls.substr(comma+1))};
            std::vector<std::array<unsigned char,4>> firstPixels;
            int firstWidth=0,firstHeight=0;
            for(size_t selected=0;selected<native.size();++selected){
                size_t execution=0;
                for(;execution<capture->executions.size();++execution)
                    if(capture->ReadEvent(capture->executions[execution].event).at("function").at("call_no")==native[selected])break;
                IM_CHECK(execution<capture->executions.size());
                w.SelectExecution(execution,true);
                IM_CHECK(WaitForCondition(ctx,[&]{return !w.Busy()&&!w.HasPendingWork()&&w.DisplayedExecution()==static_cast<int>(execution);},240));
                IM_CHECK(w.ExecutionState(execution)==gfx::PanelState::Success);
                IM_CHECK(w.LastReplayTarget().find("Owned Android EGL replay")!=std::string::npos);
                const auto& image=w.BaselineImage();IM_CHECK(image.Width()>0&&image.Height()>0);
                if(selected==0){firstWidth=image.Width();firstHeight=image.Height();for(int y=0;y<firstHeight;++y)for(int x=0;x<firstWidth;++x)firstPixels.push_back(image.Pixel(x,y));}
                else{IM_CHECK(image.Width()==firstWidth&&image.Height()==firstHeight);uint64_t changed=0;for(int y=0;y<firstHeight;++y)for(int x=0;x<firstWidth;++x)if(image.Pixel(x,y)!=firstPixels[y*firstWidth+x])++changed;ctx->LogInfo("Selected draw outputs differ at %llu pixels",static_cast<unsigned long long>(changed));IM_CHECK(changed>1000);}
                ReviewScreenshot(ctx,selected==0?"gles-before-ui":"gles-after-ui");
            }
            // Cancel a fresh selection only after its actual native runner is
            // observable, then prove that cancellation removes that process.
            const gfx::AdbConnection probe{w.ConfiguredTools().at("adb"),std::getenv("GFXRECON_GUI_GLES_SERIAL")};
            const auto package=capture->header.at("replay_package").get<std::string>();
            const auto runs="/data/data/"+package+"/files/gfxrecon-gles-replay-v1/runs";
            const auto query="for replay_pid_file in "+gfx::QuoteAndroidArgument(runs)+"/*/pid; do test -f \"$replay_pid_file\" || continue; replay_pid=$(cat \"$replay_pid_file\"); "
                "if test \"$(tr '\\000' '\\n' < /proc/$replay_pid/cmdline 2>/dev/null | head -n 1)\" = \"${replay_pid_file%/pid}/runner\"; then echo \"$replay_pid\"; fi; done";
            std::string runnerPid;
            w.SelectExecution(capture->executions.size()-3,true);
            IM_CHECK(WaitForCondition(ctx,[&]{
                if(!w.Busy())return false;
                const auto running=probe.TryShell({"run-as",package,"sh","-c",query});
                if(!running.Success()||running.output.empty())return false;
                runnerPid=std::to_string(std::stoull(running.output));return true;
            },120));
            const auto cancelledAt=std::chrono::steady_clock::now();w.CancelJob();
            IM_CHECK(WaitForCondition(ctx,[&]{return !w.Busy()&&!w.HasPendingWork();},10));
            IM_CHECK(std::chrono::steady_clock::now()-cancelledAt<std::chrono::seconds(10));
            const auto running=probe.TryShell({"run-as",package,"cat","/proc/"+runnerPid+"/cmdline"});
            IM_CHECK(running.output.find(runs)==std::string::npos);
        };
    }

    // An explicit, real-device workflow for article/tutorial capture. It uses
    // the same UI actions as the integration tests; no desktop input injection.
    // Nothing runs unless all required environment variables are supplied.
    if (std::getenv("GFXRECON_GUI_DEMO_CAPTURE") &&
        std::getenv("GFXRECON_GUI_DEMO_EXECUTION") && std::getenv("GFXRECON_GUI_DEMO_SHADER") &&
        std::getenv("GFXRECON_GUI_DEMO_SERIAL")) {
        t = IM_REGISTER_TEST(engine, "demo", "capture-demo");
        t->UserData = app;
        t->TestFunc = [](ImGuiTestContext* ctx) {
            auto& w = static_cast<App*>(ctx->Test->UserData)->Workspace();
            const auto capture = std::filesystem::u8path(std::getenv("GFXRECON_GUI_DEMO_CAPTURE"));
            const int execution = std::stoi(std::getenv("GFXRECON_GUI_DEMO_EXECUTION"));
            const uint64_t module = std::stoull(std::getenv("GFXRECON_GUI_DEMO_SHADER"));
            const std::string serial = std::getenv("GFXRECON_GUI_DEMO_SERIAL");
            auto wait = [&] { WaitForWorkspace(ctx, w); };
            if (std::getenv("GFXRECON_GUI_DEMO_VIDEO")) ctx->Sleep(1.0f);
            auto record = [&](const std::string& label) {
                if (!std::getenv("GFXRECON_GUI_DEMO_VIDEO")) return;
                const auto root = std::filesystem::u8path(std::getenv("GFXRECON_GUI_DEMO_VIDEO"));
                std::filesystem::create_directories(root);
                const auto path = root / (label + ".mp4");
                ctx->CaptureReset();
                if (const auto* viewport = ImGui::GetMainViewport()) {
                    const auto size = viewport->WorkSize;
                    ctx->CaptureArgs->InCaptureRect = ImRect(viewport->WorkPos,
                        ImVec2(viewport->WorkPos.x + std::min(1280.0f, size.x), viewport->WorkPos.y + std::min(768.0f, size.y)));
                }
                std::snprintf(ctx->CaptureArgs->InOutputFile, sizeof(ctx->CaptureArgs->InOutputFile), "%s", path.u8string().c_str());
                IM_CHECK(ctx->CaptureBeginVideo());
                IM_CHECK(std::strlen(ImGuiTestEngine_GetIO(ctx->Engine).VideoCaptureEncoderPath) > 0);
            };
            auto finish = [&](const std::string& label) {
                if (!std::getenv("GFXRECON_GUI_DEMO_VIDEO")) return;
                ctx->Sleep(0.8f);
                IM_CHECK(ctx->CaptureEndVideo());
                const auto path = std::filesystem::u8path(std::getenv("GFXRECON_GUI_DEMO_VIDEO")) / (label + ".mp4");
                IM_CHECK(std::filesystem::is_regular_file(path) && std::filesystem::file_size(path) > 0);
            };
            const std::string stage = std::getenv("GFXRECON_GUI_DEMO_STAGE") ? std::getenv("GFXRECON_GUI_DEMO_STAGE") : "all";
            IM_CHECK(std::filesystem::is_regular_file(capture));
            w.SetReplayMode(gfx::ReplayMode::Automatic);
            ctx->SetRef("//Events"); ctx->ItemClick("##event-replay-device");
            WaitForWorkspace(ctx, w);
            ctx->SetRef("//Replay device"); ctx->ItemClick((serial + " (device)").c_str());
            ctx->ItemClick("Close");
            IM_CHECK(w.ReplaySerialForTests() == serial);
            w.SetFullDrawReplay(false);
            w.SetValidationReplayForTests(false);
            w.Open(capture.u8string());
            WaitForWorkspace(ctx, w);
            IM_CHECK(w.CurrentCapture() != nullptr);
            IM_CHECK(execution >= 0 && execution < static_cast<int>(w.CurrentCapture()->executions.size()));
            const auto& submitted = w.CurrentCapture()->executions.at(execution);
            const auto& event = w.CurrentCapture()->events.at(submitted.event);
            IM_CHECK(event.draw);
            if (std::getenv("GFXRECON_GUI_DEMO_BLOCK"))
                IM_CHECK(event.block == std::stoull(std::getenv("GFXRECON_GUI_DEMO_BLOCK")));
            ClickFrame(ctx, static_cast<int>(submitted.frame));
            WaitForWorkspace(ctx, w);
            ctx->SetRef("//Events");
            // ImGui owns the collapsed tree state; reveal and click through it.
            ctx->ItemClick("Filters"); ctx->SetRef("//$FOCUSED");
            if (!ctx->ItemIsChecked("Submitted executions")) ctx->ItemClick("Submitted executions");
            ctx->PopupCloseAll(); ctx->SetRef("//Events"); ctx->Yield(3);
            ctx->ItemInputValue("##event-filter", std::to_string(event.block).c_str());
            ctx->Yield(3);
            auto* list = ctx->WindowInfo("//Events/event-list").Window;
            IM_CHECK(list != nullptr);
            ImGuiTestItemList treeItems;
            ctx->GatherItems(&treeItems, "//Events", -1);
            for (const auto& item : treeItems)
                ctx->LogInfo("EVENT ITEM %08x %s parent=%08x", item.ID, item.DebugLabel, item.ParentID);
            auto clickTree = [&](const char* label) {
                for (const auto& item : treeItems) if (std::strcmp(item.DebugLabel, label) == 0) {
                    if (!(item.StatusFlags & ImGuiItemStatusFlags_Opened)) ctx->ItemClick(item.ID);
                    return;
                }
                ctx->LogError("Missing tree item %s", label); IM_CHECK(false);
            };
            clickTree(("Frame " + std::to_string(submitted.frame)).c_str());
            clickTree(("Submit " + std::to_string(submitted.submit)).c_str());
            const std::string scope = "Render scope #" + std::to_string(submitted.invocations.empty() ? 0 : submitted.invocations.back().renderScope.empty() ? 0 : submitted.invocations.back().renderScope.front()) + " / CB " + std::to_string(event.commandBuffer);
            clickTree(scope.c_str());
            ctx->Yield(2);
            ctx->GatherItems(&treeItems, "//Events", -1);
            bool found = false;
            for (const auto& item : treeItems) if (std::strcmp(item.DebugLabel, (std::to_string(event.block) + "  " + event.name).c_str()) == 0) {
                ctx->ItemClick(item.ID); found = true; break;
            }
            IM_CHECK(found);            WaitForInspectionControls(ctx, w);
            IM_CHECK(w.SelectedExecution() == execution);
            IM_CHECK(w.DisplayedExecution() == execution);
            IM_CHECK(w.SelectedImage().Width() > 0);
            ctx->Yield(60);
            ReviewScreenshot(ctx, "capture-demo-original");
            if (stage == "all" || stage == "draw") {
            record("01-draw-modes");
            ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window);
            ctx->Sleep(0.6f);
            const char* modes[] = {"Solid coverage", "Wireframe", "Depth pass & fail", "Original"};
            const char* names[] = {"capture-demo-solid", "capture-demo-wireframe", "capture-demo-depth", "capture-demo-original-restored"};
            gfx::ImageViewer previous = w.SelectedImage();
            for (int mode = 1; mode < 4; ++mode) {
                IM_CHECK(ComboByKeyboard(ctx, "##draw-visualization", mode - w.DrawVisualization()));
                WaitForCondition(ctx, [&] { return !w.Busy() && !w.HasPendingWork() && !w.Refreshing("Image") &&
                    !w.Refreshing("Pipeline") && !w.Refreshing("Resources") && !w.Refreshing("Mesh") &&
                    w.DisplayedExecution() == execution && w.SelectedImage().Width() > 0; });
                ctx->Yield(6);
                IM_CHECK(w.DrawVisualization() == mode);
                const auto changed = ImageDifference(previous, w.SelectedImage());
                ctx->LogInfo("Draw mode %s changed %llu pixels", modes[mode - 1], static_cast<unsigned long long>(changed));
                IM_CHECK(changed > 1000 && changed != UINT64_MAX);
                ReviewScreenshot(ctx, names[mode - 1]);
                previous = w.SelectedImage();
                ctx->Sleep(0.6f);
            }
            finish("01-draw-modes");
            }
            if (stage == "all" || stage == "mesh") {
            record("02-bound-mesh");

            ImGui::SetWindowFocus("Mesh"); ctx->Yield(3);
            ctx->SetRef("//Mesh");
            WaitForInspectionControls(ctx, w);
            IM_CHECK(w.Mesh().InputVertexCount() > 0);
            const auto solidCenter = w.Mesh().PreviewCenter();
            ctx->ItemClick("mesh-views/Preview");
            IM_CHECK(ComboByKeyboard(ctx, "##mesh-space", 0));
            IM_CHECK(ComboByKeyboard(ctx, "##mesh-mode", 1));
            ctx->ItemClick("Fit");
            ctx->Yield(6);
            IM_CHECK(w.Mesh().PreviewCenter() != solidCenter);
            ReviewScreenshot(ctx, "capture-demo-mesh-local");
            if (w.Mesh().ScreenVertexCount() > 0) {
                const auto inputCenter = w.Mesh().PreviewCenter();
                IM_CHECK(ComboByKeyboard(ctx, "##mesh-space", 1));
                ctx->ItemClick("Fit");
                ctx->Yield(6);
                IM_CHECK(w.Mesh().PreviewCenter() != inputCenter);
                ReviewScreenshot(ctx, "capture-demo-mesh-screen");
            }
            ctx->Sleep(0.5f);
            finish("02-bound-mesh");
            }
            if (stage == "all" || stage == "shader") {

            const auto& stages = w.CurrentCapture()->pipelines.at(event.pipeline);
            const auto fragment = std::find_if(stages.begin(), stages.end(), [&](const auto& stage) {
                return stage.module == module && stage.stage.find("FRAGMENT") != std::string::npos;
            });
            IM_CHECK(fragment != stages.end());
            record("03-shader-edit");
            ImGui::SetWindowFocus("Pipeline"); ctx->Yield(3);
            ctx->SetRef("//Pipeline");
            ImGuiTestItemList pipelineItems;
            ctx->GatherItems(&pipelineItems, "//Pipeline", -1);            for (const auto& item : pipelineItems) if (std::strcmp(item.DebugLabel, "FS") == 0) {
                ctx->ItemClick(item.ID, ImGuiMouseButton_Left, ImGuiTestOpFlags_NoCheckHoveredId); break;
            }
            ctx->Yield(2);
            ctx->SetRef("//Pipeline");
            ctx->GatherItems(&pipelineItems, "//Pipeline", -1);
            for (const auto& item : pipelineItems) if (std::strcmp(item.DebugLabel, "View shader") == 0) {
                ctx->ItemClick(item.ID, ImGuiMouseButton_Left, ImGuiTestOpFlags_NoCheckHoveredId); break;
            }
            WaitForInspectionControls(ctx, w);
            ImGui::SetWindowFocus("Shader"); ctx->Yield(3); ctx->SetRef("//Shader");
            ctx->ItemClick("##representation", ImGuiMouseButton_Left, ImGuiTestOpFlags_NoCheckHoveredId);
            ctx->Yield(3);
            const auto* popup = ctx->GetWindowByRef("//$FOCUSED");
            IM_CHECK(popup != nullptr);
            // Popup items are on their own nav layer; select with ImGui input.
            ctx->SetInputMode(ImGuiInputSource_Keyboard);
            ctx->KeyPress(ImGuiKey_DownArrow);
            ctx->KeyPress(ImGuiKey_Enter);
            ctx->SetInputMode(ImGuiInputSource_Mouse);
            ctx->Yield(4);
            IM_CHECK(w.Editor().GetText().find("OpEntryPoint") != std::string::npos);
            ctx->ItemClick("Edit");
            auto* editor = EditorWindow(); IM_CHECK(editor != nullptr);
            ctx->MouseMoveToPos(ImVec2(editor->Pos.x + 120, editor->Pos.y + 50));
            ctx->MouseClick(ImGuiMouseButton_Left);
            ctx->KeyPress(kShortcutModifier | ImGuiKey_A);
            const auto candidatePath = std::filesystem::u8path(std::getenv("GFXRECON_GUI_DEMO_SHADER_CANDIDATE"));
            std::ifstream candidateInput(candidatePath);
            IM_CHECK(candidateInput.good());
            const std::string edited((std::istreambuf_iterator<char>(candidateInput)), std::istreambuf_iterator<char>());
            IM_CHECK(edited.find("%644 = OpVectorShuffle %v4float %419 %419 2 3 0 1") != std::string::npos);
            IM_CHECK(edited.find("OpStore %out_var_SV_Target0 %644") != std::string::npos);
            ImGui::SetClipboardText(edited.c_str());
            ctx->KeyPress(kShortcutModifier | ImGuiKey_V);
            ctx->SetRef("//Shader"); ctx->ItemClick("Compile");
            wait();
            IM_CHECK(w.Status().find("Candidate compiled and validated:") != std::string::npos);
            ReviewScreenshot(ctx, "capture-demo-shader-compiled");
            ctx->ItemClick("Apply"); wait();
            IM_CHECK(w.Status().find("Baseline/modified replay complete") != std::string::npos);
            IM_CHECK(w.ModifiedImage().Width() > 0);
            const auto shaderChanged = ImageDifference(w.BaselineImage(), w.ModifiedImage());
            ctx->LogInfo("Final-frame shader comparison changed %llu pixels", static_cast<unsigned long long>(shaderChanged));
            IM_CHECK(shaderChanged > 500000);
            ReviewScreenshot(ctx, "capture-demo-shader-applied");
            ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window);
            ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window);
            ComboByKeyboard(ctx, "Compare", 1);
            ReviewScreenshot(ctx, "capture-demo-shader-difference");
            ComboByKeyboard(ctx, "Compare", -1);
            ImGui::SetWindowFocus("Shader"); ctx->Yield(3); ctx->SetRef("//Shader");
            ctx->ItemClick("Reset shader"); wait();
            IM_CHECK(w.Status().find("Shader reset to captured original and replayed") != std::string::npos);
            // Apply already presents the matching baseline/modified comparison.
            // Do not request another diagnostic replay merely to show it.
            finish("03-shader-edit");
            }

            // Load the independently completed counter run through the Perf UI.
            if (std::getenv("GFXRECON_GUI_DEMO_PERF") && (stage == "all" || stage == "perf")) {
                record("04-gpu-counters");
                ctx->SetRef("//Events"); ctx->ItemClick("##event-perf");
                WaitForWorkspace(ctx, w);
                // Load the independently completed run through the same public
                // test-side API as the retained-result integration test. The
                // native OS file picker cannot be driven by ImGui automation.
                w.LoadPerformanceReport(std::filesystem::u8path(std::getenv("GFXRECON_GUI_DEMO_PERF")));
                WaitForWorkspace(ctx, w);
                IM_CHECK(w.PerformanceResult().is_object());
                IM_CHECK(w.PerformanceResult().at("status") == "complete");
                ctx->Yield(60);
                ReviewScreenshot(ctx, "capture-demo-counters");
                finish("04-gpu-counters");
            }
        };
    }

    t = IM_REGISTER_TEST(engine, "image", "source encoding display range thumbnails and difference");
    t->SetVarsDataType<ImageEncodingFixture>();
    t->GuiFunc = [](ImGuiTestContext* ctx) {
        auto& vars = ctx->GetVars<ImageEncodingFixture>();
        if (vars.finish) {
            vars.viewer.Release(); vars.baseline.Release(); vars.modified.Release(); vars.thumbnail.Release();
            std::error_code error; std::filesystem::remove_all(vars.directory, error); vars.cleaned = true; return;
        }
        if (!vars.initialized) {
            vars.initialized = true;
            try {
                vars.directory = std::filesystem::temp_directory_path() / ("gfx-image-encoding-gui-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
                std::filesystem::create_directories(vars.directory);
                const gfx::Image linear{2, 1, {128,128,128,37, 192,192,192,211}};
                const gfx::Image encoded{2, 1, {188,188,188,37, 224,224,224,211}};
                const gfx::Image modified{2, 1, {64,64,64,11, 128,128,128,29}};
                const gfx::Image depth{2, 1, {64,64,64,255, 191,191,191,255}};
                gfx::WriteBmp(vars.directory / "linear.bmp", linear); gfx::WritePng(vars.directory / "linear.png", linear);
                gfx::WriteBmp(vars.directory / "encoded.bmp", encoded); gfx::WritePng(vars.directory / "encoded.png", encoded);
                gfx::WritePng(vars.directory / "modified.png", modified); gfx::WriteBmp(vars.directory / "depth.bmp", depth);
                gfx::WritePng(vars.directory/"overlay.png",gfx::Image{2,1,{255,140,0,255,0,0,0,0}});
                { const float values[]{0.25f, 0.75f}; std::ofstream sidecar(vars.directory / "depth.bmp.depth.bin", std::ios::binary);
                  sidecar.write(reinterpret_cast<const char*>(values), sizeof(values)); }
                vars.baseline.LoadPng(vars.directory / "linear.png", "VK_FORMAT_R16G16B16A16_SFLOAT");
                vars.modified.LoadPng(vars.directory / "modified.png", "VK_FORMAT_R16G16B16A16_SFLOAT");
                vars.viewer.LoadBmp(vars.directory / "linear.bmp", "COLOR", "VK_FORMAT_R16G16B16A16_SFLOAT");
            } catch (const std::exception& error) { vars.error = error.what(); }
        }
        const auto* viewport = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + 20, viewport->WorkPos.y + 20), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(std::min(900.0f, viewport->WorkSize.x - 40), std::min(520.0f, viewport->WorkSize.y - 40)), ImGuiCond_Always);
        ImGui::Begin("Image encoding fixture", nullptr, ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoCollapse);
        try {
            if (vars.loadSaved) {
                vars.loadSaved = false;
                vars.viewer.LoadBmp(std::filesystem::u8path(std::getenv("GFXRECON_GUI_IMAGE_PREVIEW")), "COLOR", "VK_FORMAT_B10G11R11_UFLOAT_PACK32");
            }
            ImGui::SetNextItemWidth(160);
            if (ImGui::Combo("Source", &vars.source, "Linear BMP\0Linear PNG\0sRGB PNG\0Presentation\0Depth\0Difference\0Empty\0Depth + overlay\0")) {
                switch (vars.source) {
                case 0: vars.viewer.LoadBmp(vars.directory / "linear.bmp", "COLOR", "VK_FORMAT_R16G16B16A16_SFLOAT"); break;
                case 1: vars.viewer.LoadPng(vars.directory / "linear.png", "VK_FORMAT_R16G16B16A16_SFLOAT"); break;
                case 2: vars.viewer.LoadPng(vars.directory / "encoded.png", "VK_FORMAT_R8G8B8A8_SRGB"); break;
                case 3: vars.viewer.LoadPng(vars.directory / "encoded.png"); break;
                case 4: vars.viewer.LoadBmp(vars.directory / "depth.bmp", "DEPTH", "VK_FORMAT_D32_SFLOAT"); break;
                case 5: vars.viewer.AbsoluteDifference(vars.baseline, vars.modified); break;
                case 6: vars.viewer.Release(); break;
                case 7: vars.viewer.LoadBmp(vars.directory/"depth.bmp","DEPTH","VK_FORMAT_D32_SFLOAT");vars.viewer.SetOverlay(vars.directory/"overlay.png");break;
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Load thumbnail")) {
                const bool encoded = vars.source == 2 || vars.source == 3;
                vars.thumbnail.LoadThumbnailBmp(vars.directory / (encoded ? "encoded.bmp" : "linear.bmp"), "COLOR",
                    encoded ? "VK_FORMAT_R8G8B8A8_SRGB" : "VK_FORMAT_R16G16B16A16_SFLOAT");
            }
            ImGui::SameLine(); if (ImGui::Button("Make thumbnail")) vars.thumbnail.MakeThumbnail(vars.viewer);
            if (vars.error.empty()) { vars.viewer.Draw(); vars.uploadedMatches = UploadedImageMatchesDisplay(vars.viewer); }
            else ImGui::TextWrapped("%s", vars.error.c_str());
        } catch (const std::exception& error) { vars.error = error.what(); }
        ImGui::End();
    };
    t->TestFunc = [](ImGuiTestContext* ctx) {
        auto& vars = ctx->GetVars<ImageEncodingFixture>(); ctx->Yield(3); ctx->SetRef("//Image encoding fixture");
        IM_CHECK(vars.error.empty()); IM_CHECK(vars.viewer.SrgbDisplay());
        IM_CHECK(vars.viewer.SourceEncoding() == gfx::ImageSourceEncoding::Linear);
        IM_CHECK_EQ(vars.viewer.Pixel(0,0)[0], 128); IM_CHECK_EQ(vars.viewer.DisplayPixel(0,0)[0], 188); IM_CHECK(vars.uploadedMatches);
        ctx->ItemUncheck("sRGB"); ctx->Yield(); IM_CHECK_EQ(vars.viewer.DisplayPixel(0,0)[0], 128); IM_CHECK_EQ(vars.viewer.Pixel(0,0)[0], 128); IM_CHECK(vars.uploadedMatches);
        ctx->ItemCheck("sRGB"); ctx->ComboClick("Source/Linear PNG"); ctx->Yield();
        IM_CHECK_EQ(vars.viewer.Pixel(0,0)[3], 37); IM_CHECK_EQ(vars.viewer.DisplayPixel(0,0)[3], 37); IM_CHECK_EQ(vars.viewer.DisplayPixel(0,0)[0], 188); IM_CHECK(vars.uploadedMatches);
        ctx->ItemClick("Auto"); const auto linearRange = vars.viewer.Range();
        IM_CHECK(std::abs(linearRange.minimum - 128.0f/255) < 0.00001f && std::abs(linearRange.maximum - 192.0f/255) < 0.00001f);
        ctx->ItemUncheck("sRGB"); ctx->ItemClick("Reset"); ctx->ItemClick("Auto");
        IM_CHECK(std::abs(vars.viewer.Range().minimum - linearRange.minimum) < 0.00001f && std::abs(vars.viewer.Range().maximum - linearRange.maximum) < 0.00001f);
        IM_CHECK_EQ(vars.viewer.Pixel(0,0)[0], 128); IM_CHECK_EQ(vars.viewer.Pixel(0,0)[3], 37); IM_CHECK(vars.uploadedMatches);
        ctx->ItemClick("Reset"); ctx->ItemCheck("sRGB"); ctx->ItemClick("Make thumbnail");
        IM_CHECK(vars.thumbnail.SourceEncoding() == gfx::ImageSourceEncoding::Srgb); IM_CHECK_EQ(vars.thumbnail.Pixel(0,0)[0], 188); IM_CHECK_EQ(vars.thumbnail.DisplayPixel(0,0)[0], 188);
        IM_CHECK_EQ(vars.thumbnail.DisplayPixel(0,0)[3], 37);
        ctx->ItemClick("Load thumbnail"); IM_CHECK(vars.thumbnail.SourceEncoding() == gfx::ImageSourceEncoding::Linear); IM_CHECK_EQ(vars.thumbnail.DisplayPixel(0,0)[0], 188);
        ctx->ComboClick("Source/sRGB PNG"); ctx->Yield(); IM_CHECK(vars.viewer.SourceEncoding() == gfx::ImageSourceEncoding::Srgb);
        IM_CHECK_EQ(vars.viewer.Pixel(0,0)[0], 188); IM_CHECK_EQ(vars.viewer.DisplayPixel(0,0)[0], 188); IM_CHECK_EQ(vars.viewer.DisplayPixel(0,0)[3], 37); IM_CHECK(vars.uploadedMatches);
        ctx->ItemUncheck("sRGB"); ctx->Yield(); IM_CHECK_EQ(vars.viewer.DisplayPixel(0,0)[0], 128); IM_CHECK_EQ(vars.viewer.Pixel(0,0)[0], 188); IM_CHECK(vars.uploadedMatches);
        ctx->ItemClick("Auto"); const auto encodedRange = vars.viewer.Range();
        IM_CHECK(std::abs(encodedRange.minimum - 0.5028865f) < 0.00001f && std::abs(encodedRange.maximum - 0.7454042f) < 0.00001f);
        ctx->ItemCheck("sRGB"); ctx->ItemClick("Reset"); ctx->ItemClick("Auto");
        IM_CHECK(std::abs(vars.viewer.Range().minimum - encodedRange.minimum) < 0.00001f && std::abs(vars.viewer.Range().maximum - encodedRange.maximum) < 0.00001f);
        ctx->ItemClick("Reset"); ctx->ItemClick("Load thumbnail"); IM_CHECK(vars.thumbnail.SourceEncoding() == gfx::ImageSourceEncoding::Srgb); IM_CHECK_EQ(vars.thumbnail.DisplayPixel(0,0)[0], 188);
        ctx->ComboClick("Source/Presentation"); ctx->Yield(); IM_CHECK(vars.viewer.SourceEncoding() == gfx::ImageSourceEncoding::Srgb); IM_CHECK_EQ(vars.viewer.DisplayPixel(0,0)[0], 188);
        ctx->ComboClick("Source/Depth"); ctx->Yield(); IM_CHECK(vars.viewer.HasDepthValues()); IM_CHECK_EQ(vars.viewer.DisplayPixel(0,0)[0], 64);
        IM_CHECK((ctx->ItemInfo("sRGB").ItemFlags & ImGuiItemFlags_Disabled) != 0); ctx->ItemClick("Auto");
        IM_CHECK(std::abs(vars.viewer.Range().minimum - 0.25f) < 0.00001f && std::abs(vars.viewer.Range().maximum - 0.75f) < 0.00001f);
        ctx->ComboClick("Source/Depth + overlay");ctx->Yield();IM_CHECK(vars.viewer.HasOverlay()&&vars.viewer.HasDepthValues());
        const auto scalarRaw=vars.viewer.Pixel(0,0);IM_CHECK_EQ(scalarRaw[0],64);
        ctx->ItemClick("Auto");IM_CHECK(vars.viewer.HasOverlay()&&vars.viewer.Pixel(0,0)==scalarRaw);
        IM_CHECK(std::abs(vars.viewer.Range().minimum-.25f)<.00001f&&std::abs(vars.viewer.Range().maximum-.75f)<.00001f);
        const auto baselineRaw = vars.baseline.Pixel(0,0); ctx->ComboClick("Source/Difference"); ctx->Yield();
        IM_CHECK(!vars.viewer.HasDepthValues()); IM_CHECK(vars.viewer.SourceEncoding() == gfx::ImageSourceEncoding::Linear);
        IM_CHECK(!vars.viewer.HasOverlay());
        IM_CHECK_EQ(vars.viewer.Range().minimum, 0.0f); IM_CHECK_EQ(vars.viewer.Range().maximum, 1.0f);
        IM_CHECK((ctx->ItemInfo("sRGB").ItemFlags & ImGuiItemFlags_Disabled) == 0);
        IM_CHECK_EQ(vars.viewer.Pixel(0,0)[0], 64); IM_CHECK_EQ(vars.viewer.DisplayPixel(0,0)[0], 137);
        IM_CHECK(vars.baseline.Pixel(0,0) == baselineRaw); IM_CHECK(vars.uploadedMatches); IM_CHECK(vars.error.empty());
        if (std::getenv("GFXRECON_GUI_IMAGE_PREVIEW")) {
            vars.loadSaved = true; ctx->Yield(3);
            IM_CHECK(vars.error.empty()); IM_CHECK(vars.uploadedMatches);
            ctx->ItemCheck("sRGB"); ctx->Yield(); IM_CHECK(vars.uploadedMatches);
            ReviewScreenshot(ctx, "saved-attachment-srgb");
            ctx->ItemUncheck("sRGB"); ctx->Yield(); IM_CHECK(vars.uploadedMatches);
            ReviewScreenshot(ctx, "saved-attachment-linear");
        }
        ctx->ComboClick("Source/Empty"); ctx->Yield();
        for (const auto* control : {"R", "G", "B", "sRGB", "##range-min", "##range-max", "Auto", "Reset", "##rotate-left", "##rotate-right", "Flip H", "Flip V", "Fit", "##scale"})
            IM_CHECK(!ctx->ItemExists(control));
        vars.finish = true; ctx->Yield(2); IM_CHECK(vars.cleaned);
    };

    t = IM_REGISTER_TEST(engine, "performance", "toolbar dockable window and dense plots");
    t->UserData = app;
    t->TestFunc = [](ImGuiTestContext* ctx) {
        auto* app = static_cast<App*>(ctx->Test->UserData);
        ctx->MenuClick("//##MainMenuBar/View/Reset Layout"); ctx->Yield(4);
        using gfx::Json;
        const uint64_t origin = 1000000000000ull;
        Json result{{"schema", "gfxrecon-perf/1"}, {"status", "complete"}, {"mode", "single-frame"}, {"runs_requested", 2},
            {"policy", {{"frame", 3}, {"counter_profile", "precision"}, {"execution_model", "fresh_replay_per_run"}}},
            {"metrics", Json::array()}, {"runs", Json::array()}};
        std::map<std::string, std::vector<double>> baseline, modified;
        const std::vector<int> ids{26, 132, 143, 145, 9999};
        const std::vector<std::string> names{"Full fragment ALU instructions", "Half fragment ALU instructions", "Memory read bandwidth", "Time ALUs working", "Additional vendor activity"};
        for (int variant = 0; variant != 2; ++variant) {
            Json samples = Json::array(), counters = Json::array();
            auto& values = variant ? modified : baseline;
            for (int i = 0; i < 1; ++i) {
                const auto time = origin;
                const double elapsed = 10 + std::sin(i * 0.3) + variant * 0.2;
                samples.push_back({{"frame", 3}, {"valid", true}, {"phase", "measurement"},
                    {"start_boot_ns", time}, {"end_boot_ns", time + uint64_t(elapsed * 1e6)}, {"elapsed_ms", elapsed}});
                values["gpu_time"].push_back(elapsed);
            }
            for (size_t metric = 0; metric < ids.size(); ++metric) {
                Json points = Json::array(); const auto key = "counter_" + std::to_string(ids[metric]);
                for (int i = 0; i < 3000; ++i) {
                    if (i >= 1400 && i < 1415) continue;
                    const auto time = origin + uint64_t(i) * 10000ull;
                    const double scale = metric < 3 ? 1e9 : 1;
                    const double value = (50 + 20 * std::sin(i * 0.013 + metric) + variant * 3) * scale * (i == 1901 ? 2 : 1);
                    points.push_back({{"timestamp_boot_ns", time}, {"value", value}});
                    if (time >= origin) values[key].push_back(value);
                }
                counters.push_back({{"id", ids[metric]}, {"name", names[metric]}, {"unit", metric < 2 ? "INSTRUCTION/SECOND" : metric == 2 ? "BYTE/SECOND" : "PERCENT"},
                    {"samples", points}, {"summary", {{"coverage_estimate", 0.99}, {"gap_threshold_ns", 40000}}}});
            }
            result["runs"].push_back({{"variant", variant ? "modified" : "baseline"}, {"index", 1},
                {"gpu", {{"device", {{"device_name", "UI fixture GPU"}, {"driver_name", "Fixture driver"}, {"driver_version", 1}}},
                    {"swapchain", {{"effective", "offscreen"}}}, {"samples", samples},
                    {"counter_window", {{"start_boot_ns", origin}, {"end_boot_ns", origin + 30000000ull}, {"status", "available"}}}}},
                {"counters", {{"period_ns", 10000}, {"window_begin_boot_ns", origin}, {"window_end_boot_ns", origin + 30000000ull}, {"counters", counters}}}});
        }
        const auto firstRuns = result["runs"];
        for (auto run : firstRuns) { run["index"] = 2; result["runs"].push_back(std::move(run)); }
        for (auto* group : {&baseline, &modified}) for (auto& [key, values] : *group) {
            const auto repeated = values; values.insert(values.end(), repeated.begin(), repeated.end());
        }
        for (const auto& [key, values] : baseline) {
            int id = key == "gpu_time" ? 0 : std::stoi(key.substr(8));
            auto found = std::find(ids.begin(), ids.end(), id); const auto metric = size_t(found - ids.begin());
            Json row{{"key", key}, {"name", id ? names[metric] : "GPU frame elapsed"}, {"unit", id ? metric < 2 ? "INSTRUCTION/SECOND" : metric == 2 ? "BYTE/SECOND" : "PERCENT" : "ms"},
                {"baseline", gfx::SummarizePerfValues(values)}, {"modified", gfx::SummarizePerfValues(modified[key])},
                {"status", "available"}, {"scope", id ? "system-wide whole-loop" : "isolated render interval"}};
            if (id) row["counter_id"] = id;
            result["metrics"].push_back(row);
        }
        auto& workspace = app->Workspace(); workspace.SetPerformanceFixture(std::move(result));
        // Simulate the old floating-window preference while Perf is closed.
        // Opening it must dock immediately, without a visible move/resize step.
        if(auto* saved=ImGui::FindWindowSettingsByID(ImHashStr("Perf"))){saved->DockId=0;saved->WantApply=true;}
        ctx->SetRef("//Events");
        const auto arrow = ctx->ItemInfo("Filters"); const auto perf = ctx->ItemInfo("##event-perf");
        IM_CHECK(perf.RectFull.Min.x >= arrow.RectFull.Max.x);
        ctx->ItemClick("##event-perf"); ctx->Yield(5);
        ctx->SetRef("//Perf");
        auto* perfWindow = ctx->WindowInfo("//Perf").Window;
        IM_CHECK(perfWindow != nullptr && workspace.PerformanceOpen());
        IM_CHECK((perfWindow->Flags & (ImGuiWindowFlags_Popup | ImGuiWindowFlags_Modal | ImGuiWindowFlags_NoDocking)) == 0);
        IM_CHECK(perfWindow->HasCloseButton);
        IM_CHECK(perfWindow->DockIsActive&&perfWindow->DockId==ctx->WindowInfo("//Pipeline").Window->DockId);
        IM_CHECK(!ctx->ItemExists("Close"));
        IM_CHECK(ctx->ItemExists("Probe") && ctx->ItemExists("Open...") && ctx->ItemExists("Settings"));
        const auto tableId=ImHashStr("perf-metrics",0,perfWindow->ID);
        const auto* table=ImGui::TableFindByID(tableId);IM_CHECK(table!=nullptr&&table->ColumnsCount==5);
        IM_CHECK(ctx->ItemExists("**/Mean")&&ctx->ItemExists("**/Min")&&ctx->ItemExists("**/Max"));
        IM_CHECK(!ctx->ItemExists("**/Mean B")&&!ctx->ItemExists("**/Coverage / scope"));
        IM_CHECK(!ctx->ItemExists("**/Plot"));
        const auto extraRow=ImHashStr("###metric-row",0,ImHashStr("counter_9999",0,tableId));
        const auto memoryRow=ImHashStr("###metric-row",0,ImHashStr("counter_143",0,tableId));
        IM_CHECK((ctx->ItemInfo(extraRow).ItemFlags&ImGuiItemFlags_Disabled)==0);
        ctx->ItemClick(extraRow);ctx->Yield(3);
        IM_CHECK(workspace.PerformanceSelectedMetricsForTests().count("counter_9999")==1);
        IM_CHECK(workspace.PerformanceSelectedMetricsForTests().size()==6);
        IM_CHECK(ctx->ItemExists("##perf-metric-filter")&&!ctx->ItemExists("Filter") && !ctx->ItemExists("Warm-up") && !ctx->ItemExists("Fit"));
        const auto filterWidth=ctx->ItemInfo("##perf-metric-filter").RectFull.GetWidth();
        IM_CHECK(filterWidth>=ImGui::GetFontSize()*12&&filterWidth<ImGui::GetFontSize()*16);
        ctx->ItemInputValue("##perf-metric-filter","Memory");ctx->KeyPress(ImGuiKey_Enter);ctx->Yield(4);
        auto* plots=ctx->WindowInfo("//Perf/perf-plots").Window;IM_CHECK(plots!=nullptr&&plots->ContentSize.y>100&&plots->ContentSize.y<200);
        IM_CHECK(workspace.PerformanceSelectedMetricsForTests().size()==6);
        ctx->ItemInputValue("##perf-metric-filter","no_matching_metric");ctx->KeyPress(ImGuiKey_Enter);ctx->Yield(4);
        IM_CHECK(ctx->ItemInfo("##perf-metric-filter").RectFull.GetWidth()==filterWidth);
        IM_CHECK(ctx->WindowInfo("//Perf/perf-plots").Window->ContentSize.y<20);
        ctx->ItemInputValue("##perf-metric-filter","Additional,Memory");ctx->KeyPress(ImGuiKey_Enter);ctx->Yield(4);
        ctx->ItemClick(extraRow);ctx->Yield(3);
        IM_CHECK(workspace.PerformanceSelectedMetricsForTests().count("counter_9999")==0&&workspace.PerformanceSelectedMetricsForTests().count("counter_143")==1);
        ctx->KeyDown(ImGuiMod_Shift);ctx->ItemClick(memoryRow);ctx->KeyUp(ImGuiMod_Shift);ctx->Yield(3);
        IM_CHECK(workspace.PerformanceSelectedMetricsForTests().count("counter_143")==1&&workspace.PerformanceSelectedMetricsForTests().count("counter_9999")==1);
        ctx->ItemClick(extraRow);ctx->Yield(3);
        IM_CHECK(workspace.PerformanceSelectedMetricsForTests().count("counter_9999")==0);
        ctx->ItemClick(extraRow);ctx->Yield(3);
        const auto tableMenu=[&](const char* action){ctx->ItemClick(extraRow,ImGuiMouseButton_Right);ctx->SetRef("//$FOCUSED");ctx->ItemClick(action);ctx->Yield(3);ctx->SetRef("//Perf");};
        tableMenu("Deselect all");
        IM_CHECK(workspace.PerformanceSelectedMetricsForTests().count("counter_9999")==0&&workspace.PerformanceSelectedMetricsForTests().count("counter_143")==0);
        IM_CHECK(workspace.PerformanceSelectedMetricsForTests().count("gpu_time")==1);
        tableMenu("Select all");
        ctx->ItemInputValue("##perf-metric-filter","");ctx->KeyPress(ImGuiKey_Enter);ctx->Yield(4);
        IM_CHECK(workspace.PerformanceSelectedMetricsForTests().size()==6);
        tableMenu("Deselect all");IM_CHECK(workspace.PerformanceSelectedMetricsForTests().empty());
        IM_CHECK(ctx->WindowInfo("//Perf/perf-plots").Window->ContentSize.y<20);
        tableMenu("Select all");IM_CHECK(workspace.PerformanceSelectedMetricsForTests().size()==6);
        IM_CHECK(!ctx->ItemExists("Cancel"));
        for (const auto* old : {"Probe capabilities", "Start measurement", "Cancel measurement", "Load result...", "Load Result", "Session settings", "Show warm-up samples", "Device, cadence and sampling"})
            IM_CHECK(!ctx->ItemExists(old));
        IM_CHECK((ctx->ItemInfo("Start").ItemFlags & ImGuiItemFlags_Disabled) != 0);
        ctx->MouseMove("Open...");
        IM_CHECK(VisibleUiText(ctx).find("UI fixture GPU") == std::string::npos);
        IM_CHECK(!ctx->ItemExists("##perf-device-info"));
        ctx->SetRef("//Events");
        const auto phone=ctx->ItemInfo("##event-replay-device");
        IM_CHECK(phone.RectFull.Min.x>=ctx->ItemInfo("##event-perf").RectFull.Max.x);
        ctx->MouseMoveToPos(phone.RectFull.GetCenter());
        // Fast test runs can render 60 frames before the hover delay expires.
        ctx->SleepNoSkip(ImGui::GetStyle().HoverDelayNormal + .2f, 1.0f / 60);
        IM_CHECK(VisibleUiText(ctx).find(workspace.ReplayDeviceLabel())!=std::string::npos);
        ctx->SetRef("//Perf");ctx->MouseMove("Open...");ctx->Yield(3);
        const auto graphMenu = [&] {
            ctx->SetRef("//Perf");
            ImPlotPlot* graph = nullptr;
            for (int i = 0; i < GImPlot->Plots.GetBufSize(); ++i) {
                auto* plot = GImPlot->Plots.GetByIndex(i);
                if (plot->TitleOffset >= 0 && std::string(plot->GetTitle()) == "GPU frame elapsed") { graph = plot; break; }
            }
            IM_CHECK(graph != nullptr);
            ctx->MouseSetViewport(ctx->WindowInfo("//Perf").Window);
            ctx->MouseMoveToPos(ImVec2(graph->PlotRect.Max.x - 24, graph->PlotRect.GetCenter().y));
            ctx->MouseClick(ImGuiMouseButton_Right); ctx->Yield(2);
            ctx->SetRef("//$FOCUSED");
            IM_CHECK(!ctx->ItemExists("Warm-up") && ctx->ItemExists("Fit"));
        };
        graphMenu(); ctx->ItemClick("Fit"); ctx->Yield(4); ctx->SetRef("//Perf");
        ImPlotPlot* timing=nullptr;
        for(int i=0;i<GImPlot->Plots.GetBufSize();++i){auto* plot=GImPlot->Plots.GetByIndex(i);if(plot->TitleOffset>=0&&std::string(plot->GetTitle())=="GPU frame elapsed"){timing=plot;break;}}
        IM_CHECK(timing!=nullptr);IM_CHECK(!timing->Axes[ImAxis_X1].HasLabel());
        const auto oldX=timing->Axes[ImAxis_X1].Range,oldY=timing->Axes[ImAxis_Y1].Range;
        ctx->MouseMoveToPos(timing->PlotRect.GetCenter());ctx->MouseWheelY(2);
        const auto zoomDeadline=std::chrono::steady_clock::now()+std::chrono::seconds(1);
        while(timing->Axes[ImAxis_X1].Range.Size()>=oldX.Size()&&std::chrono::steady_clock::now()<zoomDeadline&&!ctx->IsError()){
            ctx->Yield();std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        IM_CHECK(timing->Axes[ImAxis_X1].Range.Size()<oldX.Size());
        IM_CHECK(timing->Axes[ImAxis_Y1].Range.Min==oldY.Min&&timing->Axes[ImAxis_Y1].Range.Max==oldY.Max);
        ctx->MouseMoveToPos(timing->Axes[ImAxis_X1].HoverRect.GetCenter());ctx->Yield(4);
        IM_CHECK(VisibleUiText(ctx).find("Time from frame GPU start (milliseconds)")!=std::string::npos);
        graphMenu();ctx->ItemClick("Fit");ctx->Yield(4);ctx->SetRef("//Perf");
        IM_CHECK(VisibleUiText(ctx).find("GB/s") != std::string::npos);
        for (const auto* window : GImGui->Windows) if (window->Active)
            IM_CHECK(window->DrawList->VtxBuffer.Size < 65536);
        int checkedLegends = 0;
        IM_CHECK(GImPlot != nullptr);
        for (int i = 0; i < GImPlot->Plots.GetBufSize(); ++i) {
            auto* plot = GImPlot->Plots.GetByIndex(i);
            if (plot->TitleOffset < 0 || plot->Items.GetLegendCount() == 0) continue;
            const std::string title = plot->GetTitle();
            if (title != "GPU frame elapsed" && std::find(names.begin(), names.end(), title) == names.end()) continue;
            if(title=="Memory read bandwidth") IM_CHECK(plot->Axes[ImAxis_Y1].Range.Max < 1000);
            ++checkedLegends;
            IM_CHECK(plot->Items.GetLegendCount() == 4);
            IM_CHECK(plot->Axes[ImAxis_X1].Range.Min >= -0.01 && plot->Axes[ImAxis_X1].Range.Max > 25 && plot->Axes[ImAxis_X1].Range.Max <= 35);
            for (int entry = 0; entry < plot->Items.GetLegendCount(); ++entry) {
                const std::string label = plot->Items.GetLegendLabel(entry);
                IM_CHECK(label == "baseline 1" || label == "modified 1" || label == "baseline 2" || label == "modified 2");
            }
        }
        IM_CHECK(checkedLegends > 0);
        ReviewScreenshot(ctx, "perf-window");
        IM_CHECK(perfWindow->DockIsActive && perfWindow->DockId != 0);
        const auto dockId = perfWindow->DockId;
        ctx->WindowClose("//Perf"); ctx->Yield(3);
        IM_CHECK(!workspace.PerformanceOpen());
        workspace.OpenPerformance(); ctx->Yield(3);
        IM_CHECK(workspace.PerformanceResult().at("metrics").size() == 6);
        IM_CHECK(workspace.PerformanceOpen());
        IM_CHECK(ctx->WindowInfo("//Perf").Window->DockId == dockId);
        ctx->WindowClose("//Perf");
    };

    t = IM_REGISTER_TEST(engine, "performance", "Mali counters retain raw units with readable plots");
    t->UserData = app;
    t->TestFunc = [](ImGuiTestContext* ctx) {
        using gfx::Json;
        auto& workspace = static_cast<App*>(ctx->Test->UserData)->Workspace();
        const uint64_t origin = 1000000000;
        const char* names[]{"GPU utilization", "External memory read", "Shader core count"};
        const char* units[]{"PERCENT/NONE", "BYTE/NONE", "NONE/NONE"};
        const double values[]{25,2500000,12};
        Json report{{"schema","gfxrecon-perf/1"},{"status","complete"},{"mode","single-frame"},{"runs_requested",1},
            {"policy",{{"frame",1},{"counter_profile","all"}}},{"metrics",Json::array()},{"runs",Json::array()}};
        Json counters=Json::array();
        for(int i=0;i<3;++i){
            report["metrics"].push_back({{"key","counter_"+std::to_string(65536+i)},{"counter_id",65536+i},{"name",names[i]},
                {"unit",units[i]},{"baseline",gfx::SummarizePerfValues({values[i],values[i]})}});
            counters.push_back({{"id",65536+i},{"name",names[i]},{"unit",units[i]},
                {"samples",Json::array({{{"timestamp_boot_ns",origin},{"value",values[i]}},{{"timestamp_boot_ns",origin+1000000},{"value",values[i]}}})},
                {"summary",{{"coverage_estimate",1},{"gap_threshold_ns",4000000}}}});
        }
        report["runs"].push_back({{"variant","baseline"},{"index",1},
            {"gpu",{{"counter_window",{{"status","available"},{"start_boot_ns",origin},{"end_boot_ns",origin+1000000}}}}},
            {"counters",{{"status","complete"},{"period_ns",1000000},{"counters",counters}}}});
        const auto original=report;
        workspace.SetPerformanceFixture(std::move(report));workspace.OpenPerformance();ctx->Yield(5);ctx->SetRef("//Perf");
        const auto text=VisibleUiText(ctx);
        IM_CHECK(text.find("%")!=std::string::npos&&text.find("MB")!=std::string::npos);
        for(int i=0;i<3;++i){
            ImPlotPlot* graph=nullptr;
            for(int j=0;j<GImPlot->Plots.GetBufSize();++j){auto* candidate=GImPlot->Plots.GetByIndex(j);
                if(candidate->TitleOffset>=0&&std::string(candidate->GetTitle())==names[i]){graph=candidate;break;}}
            IM_CHECK(graph!=nullptr);
            IM_CHECK(graph->Items.GetLegendCount()==1);
        }
        IM_CHECK(workspace.PerformanceResult()==original);
        ReviewScreenshot(ctx,"perf-window-mali-units");ctx->WindowClose("//Perf");
    };

    t = IM_REGISTER_TEST(engine, "performance", "unavailable counter clock retains GPU duration");
    t->UserData = app;
    t->TestFunc = [](ImGuiTestContext* ctx) {
        using gfx::Json;
        auto& workspace = static_cast<App*>(ctx->Test->UserData)->Workspace();
        workspace.SetPerformanceFixture(Json{}, true); workspace.OpenPerformance(); ctx->Yield(2);
        workspace.StartPerformanceJobFixture(20); WaitForWorkspace(ctx, workspace);
        IM_CHECK(workspace.StateFor("Perf") == gfx::PanelState::Success);
        workspace.ClosePerformance(); ctx->Yield(2);
        const auto gpuStats = gfx::SummarizePerfValues({2.5});
        const Json missing{{"mean", nullptr}, {"count", 0}, {"p95", nullptr}, {"stddev", nullptr}};
        Json report{{"schema", "gfxrecon-perf/1"}, {"status", "complete"}, {"mode", "single-frame"}, {"runs_requested", 1},
            {"policy", {{"frame", 1}, {"counter_profile", "bandwidth"}}},
            {"metrics", Json::array({{{"key", "gpu_time"}, {"name", "GPU frame elapsed"}, {"unit", "ms"}, {"baseline", gpuStats}},
                {{"key", "counter_5001"}, {"counter_id", 5001}, {"name", "Read Total"}, {"unit", "BYTE/SECOND"},
                    {"baseline", missing}, {"status", "unavailable"}}})},
            {"runs", Json::array({{{"variant", "baseline"}, {"index", 1},
                {"gpu", {{"status", "complete"}, {"samples", Json::array({{{"frame", 1}, {"valid", true}, {"elapsed_ms", 2.5},
                    {"start_boot_ns", uint64_t(18000000000000000000ull)}, {"end_boot_ns", nullptr}}})},
                    {"counter_window", {{"status", "unavailable"}, {"start_boot_ns", nullptr}, {"end_boot_ns", nullptr}, {"reason", "clock mapping rejected"}}}}},
                {"counters", {{"status", "unavailable"}, {"reason", "clock mapping rejected"}, {"window_begin_boot_ns", nullptr}, {"window_end_boot_ns", nullptr},
                    {"counters", Json::array({{{"id", 5001}, {"status", "unavailable"}, {"samples", Json::array({{{"timestamp_boot_ns", 2000}, {"value", 1e90}}})},
                        {"summary", {{"mean", nullptr}, {"coverage_estimate", nullptr}}}}})}}}}})}};
        const auto logs = PerfLogSnapshot();
        for (int variant = 0; variant < 3; ++variant) {
            auto input = report;
            if (variant == 1) input["runs"][0]["gpu"]["counter_window"]["status"] = "available"; // Null endpoints are invalid even with this status.
            if (variant == 2) {
                input["runs"][0]["gpu"]["counter_window"]["start_boot_ns"] = 1000;
                input["runs"][0]["gpu"]["counter_window"]["end_boot_ns"] = uint64_t(17000000000000000000ull);
                input["runs"][0]["counters"].update({{"status", "complete"}, {"window_begin_boot_ns", 1000},
                    {"window_end_boot_ns", uint64_t(17000000000000000000ull)}});
            }
            workspace.SetPerformanceFixture(std::move(input), true); workspace.OpenPerformance(); ctx->Yield(5); ctx->SetRef("//Perf");
            IM_CHECK(workspace.PerformanceOpen());
            IM_CHECK(workspace.StateFor("Perf") == gfx::PanelState::Success);
            IM_CHECK(workspace.PerformanceResult()["metrics"][0]["baseline"]["mean"] == 2.5);
            IM_CHECK(VisibleUiText(ctx).find("2.5") != std::string::npos);
            bool checked = false;
            for (int i = 0; i < GImPlot->Plots.GetBufSize(); ++i) {
                const auto* plot = GImPlot->Plots.GetByIndex(i);
                if (plot->TitleOffset < 0) continue;
                const std::string title = plot->GetTitle();
                if (title == "GPU frame elapsed") {
                    checked = true;
                    IM_CHECK(plot->Items.GetLegendCount() == 1);
                    IM_CHECK(plot->Axes[ImAxis_X1].Range.Min >= -0.01 && plot->Axes[ImAxis_X1].Range.Max >= 2.4 && plot->Axes[ImAxis_X1].Range.Max <= 2.6);
                }
                if (title == "Read Total") IM_CHECK(plot->Items.GetLegendCount() == 0);
            }
            IM_CHECK(checked);
            for (const auto& record : Log::Instance().RecentRecords()) if (record.category == "perf" && record.level == LogLevel::Error)
                IM_CHECK(std::find(logs.begin(), logs.end(), record.formatted) != logs.end());
            ctx->WindowClose("//Perf"); ctx->Yield(2);
        }
    };

    t = IM_REGISTER_TEST(engine, "performance", "cancellation and stale selection");
    t->UserData = app;
    t->TestFunc = [](ImGuiTestContext* ctx) {
        auto& workspace = static_cast<App*>(ctx->Test->UserData)->Workspace();
        workspace.SetPerformanceFixture(gfx::Json{}); workspace.OpenPerformance(); ctx->Yield(3);
        workspace.StartPerformanceJobFixture(); ctx->Yield(2);
        IM_CHECK(workspace.StateFor("Perf") == gfx::PanelState::Running);
        ctx->SetRef("//Perf"); IM_CHECK(ctx->ItemExists("Cancel") && !ctx->ItemExists("Start")); ctx->ItemClick("Cancel");
        WaitForWorkspace(ctx, workspace);
        IM_CHECK(!workspace.Busy()); IM_CHECK(workspace.PerformanceResult().is_null());
        IM_CHECK(workspace.StateFor("Perf") == gfx::PanelState::Inactive);
        IM_CHECK(ctx->ItemExists("Start") && !ctx->ItemExists("Cancel"));
        workspace.StartPerformanceJobFixture(); workspace.SupersedePerformanceFixtureSelection();
        WaitForWorkspace(ctx, workspace);
        IM_CHECK(!workspace.Busy()); IM_CHECK(workspace.PerformanceResult().is_null());
        IM_CHECK(workspace.Status().find("previous selection") != std::string::npos);
        IM_CHECK(workspace.StateFor("Perf") == gfx::PanelState::Inactive);
        ctx->WindowClose("//Perf");
    };

    t = IM_REGISTER_TEST(engine, "performance", "closing active window retains job and logs completion");
    t->UserData = app;
    t->TestFunc = [](ImGuiTestContext* ctx) {
        auto& workspace = static_cast<App*>(ctx->Test->UserData)->Workspace();
        workspace.SetPerformanceFixture(gfx::Json{}); workspace.OpenPerformance(); ctx->Yield(3);
        const auto previousLogs = PerfLogSnapshot();
        workspace.StartPerformanceJobFixture(2000); ctx->Yield(2);
        IM_CHECK(workspace.Busy()); IM_CHECK(workspace.StateFor("Perf") == gfx::PanelState::Running);
        ctx->WindowClose("//Perf"); ctx->Yield(2);
        IM_CHECK(!workspace.PerformanceOpen());
        IM_CHECK(workspace.Busy());
        WaitForWorkspace(ctx, workspace);
        IM_CHECK(!workspace.Busy()); IM_CHECK(workspace.PerformanceResult().at("status") == "complete");
        IM_CHECK(workspace.StateFor("Perf") == gfx::PanelState::Success);
        IM_CHECK(PerfLogAdded(previousLogs));
        workspace.OpenPerformance(); ctx->Yield(3);
        IM_CHECK(workspace.PerformanceOpen());
        IM_CHECK(workspace.PerformanceResult().at("status") == "complete");
        ctx->WindowClose("//Perf");
    };

    t = IM_REGISTER_TEST(engine, "performance", "settings remain runnable without another probe");
    t->UserData = app;
    t->TestFunc = [](ImGuiTestContext* ctx) {
        auto& workspace = static_cast<App*>(ctx->Test->UserData)->Workspace();
        workspace.ClearPerformanceFixture(); workspace.SetReplayMode(gfx::ReplayMode::Local);
        workspace.Open((std::filesystem::current_path() / "samples/windows-triangle.gfxr").u8string()); WaitForWorkspace(ctx, workspace);
        auto capture = workspace.CurrentCapture(); IM_CHECK(capture != nullptr);
        workspace.ConfigurePerformanceCaptureForTests(capture, 1, "fixture-only");
        workspace.SetPerformanceFixture(gfx::Json{}, true); workspace.OpenPerformance(); ctx->Yield(4);
        ctx->SetRef("//Perf");
        const auto canStart = [&] { return (ctx->ItemInfo("Start").ItemFlags & ImGuiItemFlags_Disabled) == 0; };
        IM_CHECK(canStart());
        IM_CHECK(!ctx->ItemExists("Mode") && !ctx->ItemExists("FPS") && !ctx->ItemExists("Warm-up ms") && !ctx->ItemExists("Measure ms"));
        IM_CHECK(!ctx->ItemExists("Counter us"));
        ctx->ItemInputValue("Runs", 2); ctx->Yield(2); IM_CHECK(canStart());
        ctx->ItemInputValue("Runs", 0); ctx->Yield(2); IM_CHECK(!canStart());
        ctx->ItemInputValue("Runs", 2); ctx->Yield(2); IM_CHECK(canStart());
        IM_CHECK(!ctx->ItemExists("Profile"));
        ctx->ItemCheck("Counters"); ctx->Yield(2); IM_CHECK(canStart());
        IM_CHECK(ctx->ItemExists("Counter us"));
        const auto counters=ctx->ItemInfo("Counters"),overrides=ctx->ItemInfo("Shader Override");
        IM_CHECK(std::abs(counters.RectFull.GetCenter().y-overrides.RectFull.GetCenter().y)<3);
        IM_CHECK(!ctx->ItemExists("Compare applied shader overrides"));
        ctx->ItemInputValue("Counter us", 2000); ctx->Yield(2); IM_CHECK(canStart());
        ctx->ItemInputValue("Counter us", 0); ctx->Yield(2); IM_CHECK(!canStart());
        ctx->ItemInputValue("Counter us", 1000); ctx->Yield(2); IM_CHECK(canStart());
        ctx->ItemInputValue("Frame",0);ctx->Yield(2);IM_CHECK(!canStart());
        ctx->ItemInputValue("Frame",1);ctx->Yield(2);IM_CHECK(canStart());
        ctx->ItemUncheck("Counters"); ctx->Yield(2); IM_CHECK(canStart());
        ctx->ItemCheck("Counters");ctx->Yield(2);IM_CHECK(canStart());
        ctx->ItemUncheck("Counters");ctx->Yield(2);IM_CHECK(canStart());
        IM_CHECK(!ctx->ItemExists("Counter us"));
        ctx->MouseMove("Shader Override");
        const auto tooltipDeadline=std::chrono::steady_clock::now()+std::chrono::seconds(1);
        bool overrideTooltipVisible=false;
        do {
            overrideTooltipVisible=VisibleUiText(ctx).find("Compare applied shader overrides")!=std::string::npos;
            if(!overrideTooltipVisible)std::this_thread::sleep_for(std::chrono::milliseconds(5));
        } while(!overrideTooltipVisible&&std::chrono::steady_clock::now()<tooltipDeadline&&!ctx->IsError());
        IM_CHECK(overrideTooltipVisible);
        ReviewScreenshot(ctx,"perf-settings-ready");
        ctx->WindowClose("//Perf");
    };

    t = IM_REGISTER_TEST(engine, "performance", "local timing uses shared session core");
    t->UserData = app;
    t->TestFunc = [](ImGuiTestContext* ctx) {
        auto& workspace = static_cast<App*>(ctx->Test->UserData)->Workspace();
        const auto file = std::filesystem::current_path() / "samples/windows-triangle.gfxr";
        IM_CHECK(std::filesystem::is_regular_file(file));
        workspace.ClearPerformanceFixture(); workspace.SetReplayMode(gfx::ReplayMode::Local);
        workspace.Open(file.u8string()); WaitForWorkspace(ctx, workspace);
        IM_CHECK(workspace.CurrentCapture() != nullptr);
        workspace.OpenPerformance(); WaitForWorkspace(ctx, workspace);
        ctx->SetRef("//Perf");
        ctx->ItemCheck("Counters"); WaitForWorkspace(ctx, workspace);
        const auto probeLogs = PerfLogSnapshot();
        ctx->ItemClick("Probe"); WaitForWorkspace(ctx, workspace);
        IM_CHECK(workspace.StateFor("Perf") != gfx::PanelState::Failed);
        IM_CHECK((ctx->ItemInfo("Start").ItemFlags & ImGuiItemFlags_Disabled) == 0);
        IM_CHECK(PerfLogAdded(probeLogs));
        ctx->ItemUncheck("Counters");
        ctx->Yield(2);
        IM_CHECK((ctx->ItemInfo("Start").ItemFlags & ImGuiItemFlags_Disabled) == 0);
        ctx->ItemClick("Start"); WaitForWorkspace(ctx, workspace);
        IM_CHECK(workspace.PerformanceResult().at("status") == "complete");
        IM_CHECK(workspace.PerformanceResult().at("mode") == "single-frame");
        IM_CHECK(workspace.PerformanceResult().at("runs")[0].at("gpu").at("samples")[0].at("valid") == true);
        IM_CHECK(workspace.StateFor("Perf") == gfx::PanelState::Success);
        ctx->WindowClose("//Perf"); workspace.SetReplayMode(gfx::ReplayMode::Automatic);
    };

    if (std::getenv("GFXRECON_GUI_PERF_CAPTURE") && std::getenv("GFXRECON_GUI_PERF_INDEX") && std::getenv("GFXRECON_GUI_PERF_SERIAL")) {
        t = IM_REGISTER_TEST(engine, "performance-device", "fresh frame counters from performance window"); t->UserData = app;
        t->TestFunc = [](ImGuiTestContext* ctx) {
            auto& workspace = static_cast<App*>(ctx->Test->UserData)->Workspace();
            auto capture = gfx::ReadCapture(std::filesystem::u8path(std::getenv("GFXRECON_GUI_PERF_INDEX")));
            capture->source = std::filesystem::u8path(std::getenv("GFXRECON_GUI_PERF_CAPTURE")); capture->fingerprint = gfx::Sha256File(capture->source);
            workspace.ConfigurePerformanceCaptureForTests(capture, 3, std::getenv("GFXRECON_GUI_PERF_SERIAL"));
            workspace.OpenPerformance(); WaitForWorkspace(ctx, workspace); ctx->SetRef("//Perf");
            ctx->ItemCheck("Counters"); ctx->ItemClick("Probe"); WaitForWorkspace(ctx, workspace);
            IM_CHECK((ctx->ItemInfo("Start").ItemFlags & ImGuiItemFlags_Disabled) == 0);
            ctx->ItemClick("Start"); WaitForWorkspace(ctx, workspace);
            if (!workspace.PerformanceResult().is_object()) { IM_CHECK(false && "Device performance run failed; inspect workspace status and retained artifacts"); return; }
            IM_CHECK(workspace.PerformanceResult().at("status") == "complete");
            IM_CHECK(workspace.PerformanceResult().at("mode") == "single-frame");
            const auto& run = workspace.PerformanceResult().at("runs")[0];
            IM_CHECK(run.at("gpu").at("samples").size() == 1);
            IM_CHECK(run.at("counters").at("status") == "complete" || run.at("counters").at("status") == "sparse" || run.at("counters").at("status") == "unavailable");
            ctx->Yield(5); ReviewScreenshot(ctx, "perf-window-device"); ctx->WindowClose("//Perf");
        };
    }

    if (std::getenv("GFXRECON_GUI_PERF_RESULT")) {
        t = IM_REGISTER_TEST(engine, "performance-retained", "real result in dockable window"); t->UserData = app;
        t->TestFunc = [](ImGuiTestContext* ctx) {
            auto& workspace = static_cast<App*>(ctx->Test->UserData)->Workspace();
            WaitForWorkspace(ctx, workspace);
            const auto reportPath = std::filesystem::u8path(std::getenv("GFXRECON_GUI_PERF_RESULT"));
            std::ifstream input(reportPath);
            IM_CHECK(input.good());
            auto report = gfx::Json::parse(input);
            bool qualityWarning = false;
            for (const auto& run : report.value("runs", gfx::Json::array())) {
                if (run.contains("gpu") && run.at("gpu").is_object() && run.at("gpu").contains("sustained") && run.at("gpu").at("sustained").is_object())
                    qualityWarning = qualityWarning || run.at("gpu").at("sustained").value("missed_deadlines", uint64_t(0)) > 0;
            }
            for (const auto& comparison : report.value("comparisons", gfx::Json::array()))
                qualityWarning = qualityWarning || comparison.value("status", "") != "comparable";
            const auto logs = PerfLogSnapshot();
            workspace.LoadPerformanceReport(reportPath);
            // Open while the real loader owns the job, so merely viewing a
            // saved report cannot launch a device capability probe.
            workspace.OpenPerformance(); WaitForWorkspace(ctx, workspace); ctx->Yield(4);
            IM_CHECK(!workspace.Busy());
            IM_CHECK(workspace.StateFor("Perf") == (qualityWarning ? gfx::PanelState::Warning : gfx::PanelState::Success));
            IM_CHECK(PerfLogAdded(logs));
            if (qualityWarning) IM_CHECK(PerfWarningAdded(logs));
            IM_CHECK(workspace.PerformanceOpen());
            auto* window = ctx->WindowInfo("//Perf").Window;
            IM_CHECK(window != nullptr && (window->Flags & (ImGuiWindowFlags_Popup | ImGuiWindowFlags_Modal | ImGuiWindowFlags_NoDocking)) == 0);
            IM_CHECK(window->DockIsActive&&window->DockId==ctx->WindowInfo("//Pipeline").Window->DockId);
            IM_CHECK(workspace.PerformanceResult().at("status") == "complete");
            ctx->SetRef("//Perf");
            IM_CHECK(ctx->ItemExists("Open...") && ctx->ItemExists("Start") && !ctx->ItemExists("Cancel"));
            IM_CHECK(!ctx->ItemExists("Load result...") && !ctx->ItemExists("Device, cadence and sampling"));
            ReviewScreenshot(ctx, "perf-window-retained");
            ctx->WindowClose("//Perf");
        };
    }

    t = IM_REGISTER_TEST(engine, "image-toolbar", "compact mode and scale placement"); t->UserData = app;
    t->TestFunc = [](ImGuiTestContext* ctx) {
        auto& workspace = static_cast<App*>(ctx->Test->UserData)->Workspace();
        workspace.ClearPerformanceFixture(); workspace.SetReplayMode(gfx::ReplayMode::Local);
        if (!workspace.CurrentCapture()) {
            ctx->WindowFocus("//Image"); ctx->Yield(3); ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window);
            for (const auto* control : {"##draw-visualization", "##indirect-subdraw", "R", "sRGB", "Fit", "##scale"})
                IM_CHECK(!ctx->ItemExists(control));
            ReviewScreenshot(ctx, "image-toolbar-empty");
        }
        workspace.Open((std::filesystem::current_path() / "samples/windows-triangle.gfxr").u8string()); WaitForWorkspace(ctx, workspace);
        workspace.SelectExecution(0, true); WaitForWorkspace(ctx, workspace);
        IM_CHECK(workspace.SelectedExecution() == 0);
        IM_CHECK(workspace.CurrentCapture()->events[workspace.SelectedEvent()].name.rfind("vkCmdDraw", 0) == 0);
        ctx->WindowFocus("//Image"); ctx->DockClear("Image", nullptr);
        ctx->WindowResize("//Image", ImVec2(1550, 850)); ctx->WindowMove("//Image", ImVec2(20, 40)); ctx->Yield(4);
        ctx->WindowCollapse("//Image", false); ctx->Yield(3);
        ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window);
        ReviewScreenshot(ctx, "image-toolbar-before-controls");
        const auto checkRows = [&](bool indirect) {
            const auto mode = ctx->ItemInfo("##draw-visualization"), subdraw = ctx->ItemInfo("##indirect-subdraw"), red = ctx->ItemInfo("R");
            if (ctx->IsError()) return;
            IM_CHECK(mode.RectFull.Max.x < subdraw.RectFull.Min.x);
            IM_CHECK(std::abs(mode.RectFull.GetCenter().y - subdraw.RectFull.GetCenter().y) < 3);
            IM_CHECK(std::abs(mode.RectFull.GetWidth() - ImGui::GetFontSize()*5) < 1);
            IM_CHECK(std::abs(mode.RectFull.GetWidth() - subdraw.RectFull.GetWidth()) < 1);
            IM_CHECK(((subdraw.ItemFlags & ImGuiItemFlags_Disabled) == 0) == indirect);
            IM_CHECK(red.RectFull.Min.y > mode.RectFull.Max.y);
            for (const auto* control : {"G", "B", "sRGB", "##range-min", "##range-max", "Auto", "Reset"})
                IM_CHECK(std::abs(ctx->ItemInfo(control).RectFull.GetCenter().y - red.RectFull.GetCenter().y) < 3);
            const auto scale = ctx->ItemInfo("##scale"), flip = ctx->ItemInfo("Flip V"), fit = ctx->ItemInfo("Fit");
            IM_CHECK(std::abs(scale.RectFull.GetCenter().y - mode.RectFull.GetCenter().y) < 3);
            const auto rotate = ctx->ItemInfo("##rotate-left");
            IM_CHECK(rotate.RectFull.Min.x - subdraw.RectFull.Max.x >= ImGui::GetStyle().ItemSpacing.x * 3);
            IM_CHECK(flip.RectFull.Max.x < fit.RectFull.Min.x && fit.RectFull.Max.x < scale.RectFull.Min.x);
            IM_CHECK(fit.RectFull.Min.x - flip.RectFull.Max.x >= ImGui::GetStyle().ItemSpacing.x * 3);
            for (const auto* control : {"##rotate-left", "##rotate-right", "Flip H", "Flip V", "Fit"})
                IM_CHECK(std::abs(ctx->ItemInfo(control).RectFull.GetCenter().y - scale.RectFull.GetCenter().y) < 3);
        };
        checkRows(false); if (ctx->IsError()) return;
        if (!workspace.SelectedImage().Width()) { IM_CHECK(false && "Draw output image was not loaded"); return; }
        const auto original = workspace.SelectedImage().Pixel(0, 0);
        ctx->ItemClick("Flip V"); IM_CHECK(workspace.SelectedImage().Orientation().vertical);
        ctx->ItemClick("Flip V"); IM_CHECK(!workspace.SelectedImage().Orientation().vertical);
        IM_CHECK(workspace.SelectedImage().Pixel(0, 0) == original);
        ctx->ComboClick("##draw-visualization/Solid coverage"); WaitForWorkspace(ctx, workspace);
        IM_CHECK(workspace.DrawVisualization() == 1);
        ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window); ctx->ComboClick("##draw-visualization/Original"); WaitForWorkspace(ctx, workspace);
        IM_CHECK(workspace.DrawVisualization() == 0);
        ReviewScreenshot(ctx, "image-toolbar-compact");
        workspace.Open((std::filesystem::current_path() / "samples/indirect-triangles.gfxr").u8string()); WaitForWorkspace(ctx, workspace);
        workspace.SelectExecution(0, true); WaitForWorkspace(ctx, workspace);
        ctx->WindowFocus("//Image"); ctx->Yield(3); ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window);
        checkRows(true); if (ctx->IsError()) return;
        ctx->ComboClick("##indirect-subdraw/###subdraw-1"); WaitForWorkspace(ctx, workspace); IM_CHECK_EQ(workspace.SelectedSubdraw(), 1);
        ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window); checkRows(true);
        ReviewScreenshot(ctx, "image-toolbar-indirect");
        ctx->WindowResize("//Image", ImVec2(600, 850)); ctx->Yield(4);
        const auto document = ctx->WindowInfo("//Image/image-document").Window;
        IM_CHECK(document->ScrollbarX && document->ContentSize.x > document->InnerRect.GetWidth());
        ctx->SetRef(document);
        IM_CHECK(std::abs(ctx->ItemInfo("##scale").RectFull.GetCenter().y - ctx->ItemInfo("Flip V").RectFull.GetCenter().y) < 3);
        ReviewScreenshot(ctx, "image-toolbar-narrow");
    };

    t = IM_REGISTER_TEST(engine, "shell", "app starts and menu bar exists");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        // ItemInfo with full menu-bar path doubles as the existence check and
        // spins until the item appears (hooks arm a frame after the query).
        ImGuiTestItemInfo file =
            ctx->ItemInfo("//##MainMenuBar/##MenuBar/File", ImGuiTestOpFlags_NoError);
        IM_CHECK(file.ID != 0);
        ctx->MenuClick("//##MainMenuBar/View");
        ctx->MenuClick("//##MainMenuBar/Help");
        ctx->PopupCloseAll();
    };

    t = IM_REGISTER_TEST(engine, "shell", "live session picker preserves the offline document");
    t->UserData = app;
    t->TestFunc = [](ImGuiTestContext* ctx) {
        auto& w = static_cast<App*>(ctx->Test->UserData)->Workspace();
        const auto capture = w.CurrentCapture();
        ctx->MenuClick("//##MainMenuBar/File/Live injection...");
        ctx->SetRef("//Live injection");
        IM_CHECK(ctx->ItemExists("Browse journal..."));
        IM_CHECK(ctx->ItemExists("Browse job folder..."));
        ctx->ItemClick("##live-session-path");
        ctx->KeyChars("missing-test-gles-session/device-journal.json");
        ctx->ItemClick("Attach");
        IM_CHECK(WaitForCondition(ctx, [&] { return w.LiveInspectionOpenForTests(); }, 5));
        IM_CHECK(w.LiveInspectionSnapshotForTests().value("connection", "").find("no_session:") == 0);
        IM_CHECK(!w.Busy());
        IM_CHECK(w.CurrentCapture() == capture);
        // There is no File menu item for detach; it is the Events phone button, which needs a
        // real session. A journal that could not be read has none, so nothing can be detached
        // and the Live injection entry is already free.
        IM_CHECK(!ctx->ItemExists("//##MainMenuBar/File/Detach Live Session"));
        IM_CHECK(!w.LiveInjectionBusy());
        IM_CHECK(w.CurrentCapture() == capture);
        ctx->Yield(4);
        const auto* frames = ImGui::FindWindowByName("Frames");
        IM_CHECK(!frames || (!frames->Active && !frames->DockNode));
        const auto* console = ImGui::FindWindowByName("Console");
        IM_CHECK(console && console->Active && console->DockTabIsVisible);
        w.RequestDetachLiveInspection();
        ctx->Yield(4);
        frames = ImGui::FindWindowByName("Frames");
        IM_CHECK(frames && frames->Active && frames->DockId == console->DockId);
    };

    if (std::getenv("GFXRECON_GUI_LIVE_SESSION") && std::getenv("GFXRECON_GUI_LIVE_PROGRAM")) {
        t = IM_REGISTER_TEST(engine, "live-gles", "borrowed session feeds shaders inputs and Locate");
        t->UserData = app;
        t->TestFunc = [](ImGuiTestContext* ctx) {
            auto& w = static_cast<App*>(ctx->Test->UserData)->Workspace();
            const std::string query = std::getenv("GFXRECON_GUI_LIVE_PROGRAM");
            auto snapshot = [&] { return w.LiveInspectionSnapshotForTests(); };
            ctx->MenuClick("//##MainMenuBar/File/Live injection...");
            ctx->SetRef("//Live injection");
            ctx->ItemClick("##live-session-path");
            ctx->KeyChars(std::getenv("GFXRECON_GUI_LIVE_SESSION"));
            ctx->ItemClick("Attach");
            IM_CHECK(WaitForCondition(ctx, [&] { return snapshot().value("complete", false); }, 60));
            ctx->SetRef("//Events");
            ctx->ItemClick("##live-refresh");
            IM_CHECK(WaitForCondition(ctx, [&] { return snapshot().value("complete", false); }, 60));
            ctx->ItemClick("##live-program-search");
            ctx->KeyChars(query.c_str());
            ctx->KeyPress(ImGuiKey_Enter);
            std::string target;
            uint64_t latestFrame = 0;
            const auto rows = snapshot().at("programs");
            for (const auto& row : rows) {
                const auto identity = row.value("identity", "");
                const auto frame = row.value("last_draw_frame", uint64_t{0});
                const auto preview = row.value("preview", gfx::Json());
                const bool matches = identity.find(query) != std::string::npos ||
                    (preview.is_string() && preview.get_ref<const std::string&>().find(query) != std::string::npos);
                if (row.value("retired", false) || !row.value("identity_resolved", false) || !matches) continue;
                if (target.empty() || frame > latestFrame) { target = identity; latestFrame = frame; }
            }
            IM_CHECK(!target.empty());
            // The filtered view is a subset of the assembled snapshot and still reports the full count.
            const auto visible = w.LiveInspectionVisibleRowsForTests();
            IM_CHECK(!visible.empty());
            IM_CHECK(std::find(visible.begin(), visible.end(), target) != visible.end());
            IM_CHECK(visible.size() <= rows.size());
            IM_CHECK(snapshot().value("auto_solid", false));
            ctx->ItemClick("##live-auto-solid"); // Exercise manual Shader actions first.
            const auto tableLocked = [&] {
                for (auto* window : GImGui->Windows)
                    if (window->Active && std::string_view(window->Name).find("live-programs-v3") != std::string_view::npos)
                        return (window->Flags & ImGuiWindowFlags_NoInputs) == ImGuiWindowFlags_NoInputs;
                return false;
            };
            // Click in Repl., not Draws, to exercise the row-spanning hit box.
            const auto rowItem = ctx->ItemInfo(("**/" + target).c_str());
            const auto replHeader = ctx->ItemInfo("**/Repl.");
            IM_CHECK(rowItem.ID && replHeader.ID);
            ctx->MouseMoveToPos(ImVec2(replHeader.RectFull.GetCenter().x, rowItem.RectFull.GetCenter().y));
            ctx->MouseClick();
            IM_CHECK(tableLocked());
            IM_CHECK(WaitForCondition(ctx, [&] { return snapshot().value("program", gfx::Json()).is_object() && !tableLocked(); }, 20));
            IM_CHECK(snapshot().value("selected", "") == target);
            ctx->ItemClick(("**/" + target).c_str(), ImGuiMouseButton_Right);
            ctx->ItemClick("//$FOCUSED/Rename…");
            ctx->SetRef("//Rename event");
            ctx->ItemInputValue("##event-name", "Left hand"); // Enter saves the modal.
            ctx->SetRef("//Events");
            ctx->ItemInputValue("##live-program-search", "Left hand");
            IM_CHECK(w.LiveInspectionVisibleRowsForTests() == std::vector<std::string>{target});
            IM_CHECK(VisibleUiText(ctx).find("Left hand") != std::string::npos);
            ctx->ItemInputValue("##live-program-search", query.c_str());
            if (std::getenv("GFXRECON_GUI_LIVE_READ_ONLY")) {
                ctx->ItemClick("##live-phone");
                IM_CHECK(!w.LiveInspectionOpenForTests());
                return;
            }
            // Sorting and filtering must not change which program is selected.
            const auto headerClick = [&](const char* label) {
                ImGuiTestItemList items;
                ctx->GatherItems(&items, "//Events", -1);
                for (const auto& item : items)
                    if (std::strcmp(item.DebugLabel, label) == 0) { ctx->ItemClick(item.ID); ctx->Yield(3); return true; }
                ctx->LogError("Missing Events column header %s", label);
                return false;
            };
            const auto rowsBy = [&](const char* label) {
                const auto ordered = w.LiveInspectionVisibleRowsForTests();
                std::map<std::string, const gfx::Json*> index;
                for (const auto& row : rows) index.emplace(row.value("identity", ""), &row);
                std::vector<uint64_t> keys;
                for (const auto& identity : ordered) {
                    const auto found = index.find(identity);
                    if (found == index.end()) { keys.push_back(0); continue; }
                    keys.push_back(std::string(label) == "Draws" ? found->second->value("draws", uint64_t{0}) :
                        found->second->value("last_draw_frame", uint64_t{0}));
                }
                return keys;
            };
            const auto sorted = [](const std::vector<uint64_t>& keys) {
                return std::is_sorted(keys.begin(), keys.end()) || std::is_sorted(keys.rbegin(), keys.rend());
            };
            const auto keepsTarget = [&] {
                const auto shown = w.LiveInspectionVisibleRowsForTests();
                return std::find(shown.begin(), shown.end(), target) != shown.end();
            };
            // Equal sort keys must keep ascending identity order, and the cycle must reach a sorted state
            // without ever changing the selection, the row count or which rows are shown.
            const auto tieOrderHolds = [&](const char* label) {
                const auto ordered = w.LiveInspectionVisibleRowsForTests();
                std::map<std::string, const gfx::Json*> index;
                for (const auto& row : rows) index.emplace(row.value("identity", ""), &row);
                const auto keyOf = [&](const std::string& identity) {
                    const auto found = index.find(identity);
                    return found == index.end() ? uint64_t{0} : std::string(label) == "Draws" ?
                        found->second->value("draws", uint64_t{0}) : found->second->value("last_draw_frame", uint64_t{0});
                };
                for (size_t i = 1; i < ordered.size(); ++i)
                    if (keyOf(ordered[i - 1]) == keyOf(ordered[i]) && !(ordered[i - 1] < ordered[i])) return false;
                return true;
            };
            int monotonicStates = 0;
            std::vector<std::vector<uint64_t>> orders;
            for (int click = 0; click < 3; ++click) {
                IM_CHECK(headerClick("Draws"));
                IM_CHECK(snapshot().value("selected", "") == target);
                IM_CHECK(keepsTarget());
                const auto keys = rowsBy("Draws");
                IM_CHECK(keys.size() == visible.size());
                orders.push_back(keys);
                if (!sorted(keys)) continue;
                ++monotonicStates;
                IM_CHECK(tieOrderHolds("Draws"));
            }
            IM_CHECK(monotonicStates >= 1);
            if (!orders.front().empty() && std::any_of(orders.front().begin(), orders.front().end(), [&](uint64_t value) {
                return value != orders.front().front();
            })) IM_CHECK(std::adjacent_find(orders.begin(), orders.end(), std::not_equal_to<>()) != orders.end());
            // Every column carries a title; the last draw frame is now the row tooltip.
            IM_CHECK(headerClick("Colour"));
            IM_CHECK(snapshot().value("selected", "") == target);
            IM_CHECK(keepsTarget());
            IM_CHECK(headerClick("State"));
            IM_CHECK(headerClick("Repl."));
            IM_CHECK(snapshot().value("selected", "") == target);
            IM_CHECK(keepsTarget());
            // Clearing the search keeps the same program selected and restores every snapshot row.
            ctx->ItemClick("##live-program-search");
            ctx->KeyPress(kShortcutModifier | ImGuiKey_A);
            ctx->KeyPress(ImGuiKey_Delete);
            ctx->KeyPress(ImGuiKey_Enter);
            ctx->Yield(3);
            IM_CHECK(snapshot().value("selected", "") == target);
            IM_CHECK(w.LiveInspectionVisibleRowsForTests().size() == rows.size());
            const auto program = snapshot().at("program");
            IM_CHECK(!program.at("original").value("vertex", "").empty());
            IM_CHECK(!program.at("original").value("fragment", "").empty());
            IM_CHECK(WaitForCondition(ctx, [&] { return snapshot().value("screen_samples", 0u) >= 2; }, 15));
            ImGui::SetWindowFocus("Image");
            ctx->Yield(3);
            ctx->SetRef("//Image");
            const auto textures = program.value("textures", gfx::Json::array());
            IM_CHECK(!textures.empty());
            std::string sampler;
            for (const auto& row : textures)
                if (row.value("texture", 0u) && row.value("sampler_type", "") == "sampler2D") { sampler = row.value("uniform", ""); break; }
            IM_CHECK(!sampler.empty());
            if (query == "f84981f7d85a965b") {
                for (const auto& row : textures)
                    if (row.value("uniform", "") == "ps0" && row.value("texture", 0u)) sampler = "ps0";
            }
            auto sampleThumbnail = [&] {
                auto* inputs = ctx->WindowInfo("//Image/live-inputs").Window;
                if (!inputs) return false;
                // Use the child window and the same ID stack as the binding row.
                // The desired sampler can be below the clipped portion of the sidebar.
                ctx->SetRef(inputs);
                ctx->Yield(3);
                // The visible sampler names schedule their own previews.
                return WaitForCondition(ctx, [&] { return snapshot().value("thumbnail", false); }, 20);
            };
            IM_CHECK(sampleThumbnail());
            ReviewScreenshot(ctx, "live-gles-inputs");
            if (const char* requestedSerial = std::getenv("GFXRECON_GUI_LIVE_CAMERA_SERIAL")) {
                const auto readJournal = gfx::ReadGlesLiveSession(std::filesystem::u8path(std::getenv("GFXRECON_GUI_LIVE_SESSION")));
                IM_CHECK(readJournal.serial == requestedSerial);
                const std::string serial = requestedSerial;
                const std::string driver = std::getenv("GFXRECON_GUI_LIVE_CAMERA_DRIVER") ?
                    std::getenv("GFXRECON_GUI_LIVE_CAMERA_DRIVER") : "";
                const std::string python = std::getenv("GFXRECON_GUI_LIVE_CAMERA_PYTHON") ?
                    std::getenv("GFXRECON_GUI_LIVE_CAMERA_PYTHON") : "";
                IM_CHECK(!driver.empty() && !python.empty());
                const auto* screen = w.LiveInspectionScreenForTests();
                IM_CHECK(screen && screen->Width() > 0 && screen->Height() > 0);
                const int width = screen->Width(), height = screen->Height();
                const unsigned beforeSamples = snapshot().value("screen_samples", 0u);
                std::vector<std::array<unsigned char, 4>> before;
                for (int y = height / 4; y < height * 3 / 5; y += 16)
                    for (int x = width / 6; x < width * 5 / 6; x += 16) before.push_back(screen->Pixel(x, y));
                ReviewScreenshot(ctx, "live-gles-camera-before");
                // Drive the existing project camera recipe with its pinned, rotation-aware input helper.
                auto sweep = std::async(std::launch::async, [=] {
                    gfx::ProcessRequest request{python, {driver, serial}};
                    request.timeout = std::chrono::seconds(20);
                    const auto result = gfx::RunProcess(request);
                    if (!result.Success()) LOGE("test") << "Camera driver failed: " << result.output;
                    else LOGI("test") << "Camera driver: " << result.output;
                    return result.Success();
                });
                IM_CHECK(WaitForCondition(ctx, [&] {
                    return sweep.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
                }, 22));
                IM_CHECK(sweep.get());
                const unsigned samplesAtSweepEnd = snapshot().value("screen_samples", 0u);
                IM_CHECK(WaitForCondition(ctx, [&] {
                    return snapshot().value("screen_samples", 0u) >= samplesAtSweepEnd + 2;
                }, 12));
                size_t compared = 0, moved = 0;
                for (int y = height / 4; y < height * 3 / 5; y += 16)
                    for (int x = width / 6; x < width * 5 / 6; x += 16) {
                        const auto p = screen->Pixel(x, y), prior = before[compared++];
                        moved += std::max({std::abs(int(p[0]) - prior[0]), std::abs(int(p[1]) - prior[1]),
                                           std::abs(int(p[2]) - prior[2])}) > 32;
                    }
                ctx->LogInfo("Camera sweep: %u new GUI screen samples; %.1f%% of interior points changed",
                             snapshot().value("screen_samples", 0u) - beforeSamples, 100.0 * moved / compared);
                IM_CHECK(moved * 20 > compared);
                ReviewScreenshot(ctx, "live-gles-camera-after");
            }
            ImGui::SetWindowFocus("Shader");
            ctx->Yield(3);
            ctx->SetRef("//Shader");
            ReviewScreenshot(ctx, "live-gles-original-vertex");
            // Stage, view, Apply, Revert and Locate share one toolbar line.
            const auto apply = ctx->ItemInfo("Apply");
            const auto revert = ctx->ItemInfo("Revert");
            const auto stage = ctx->ItemInfo("##live-stage");
            const auto view = ctx->ItemInfo("##live-view");
            IM_CHECK(apply.ID != 0 && revert.ID != 0 && stage.ID != 0 && view.ID != 0);
            IM_CHECK(std::abs(apply.RectFull.GetCenter().y - revert.RectFull.GetCenter().y) < 3);
            IM_CHECK(std::abs(stage.RectFull.GetCenter().y - view.RectFull.GetCenter().y) < 3);
            IM_CHECK(std::abs(apply.RectFull.GetCenter().y - stage.RectFull.GetCenter().y) < 3);
            IM_CHECK(apply.RectFull.Min.x > stage.RectFull.Max.x);
            IM_CHECK(ComboDiscovered(ctx, "##live-stage", "Fragment"));
            ReviewScreenshot(ctx, "live-gles-original-fragment");
            IM_CHECK(ComboDiscovered(ctx, "##live-view", "Custom stage"));
            IM_CHECK(!snapshot().value("read_only", true));
            ctx->ItemClick("Locate");
            IM_CHECK(WaitForCondition(ctx, [&] {
                return snapshot().at("status").value("highlight", gfx::Json::object()).value("state", "") == "active";
            }, 8));
            IM_CHECK(snapshot().value("read_only", false));
            // Agent status can reach the GUI before the independent screen worker.
            // Do not save the retained pre-pulse image as the active capture.
            IM_CHECK(WaitForCondition(ctx, [&] {
                const auto s = snapshot();
                return s.value("screen_during_pulse", false) && s.value("pulse", "").find("Locate: active") == 0;
            }, 4));
            ReviewScreenshot(ctx, "live-gles-locate-active");
            IM_CHECK(WaitForCondition(ctx, [&] { return snapshot().value("pulse", "").find("Locate expired:") == 0; }, 10));
            IM_CHECK(snapshot().value("pulse_samples", 0u) >= 2);
            IM_CHECK(!snapshot().value("read_only", true));
            const auto pulse = snapshot().at("status").at("highlight");
            ctx->LogInfo("Locate: %u display samples, first draw %lld ms, deadline %lld ms, %llu highlighted draws",
                         snapshot().value("pulse_samples", 0u),
                         static_cast<long long>(pulse.at("started_monotonic_ms").get<int64_t>()),
                         static_cast<long long>(pulse.at("deadline_monotonic_ms").get<int64_t>()),
                         static_cast<unsigned long long>(pulse.value("highlighted_draws", uint64_t{0})));
            IM_CHECK(pulse.at("deadline_monotonic_ms").get<int64_t>() - pulse.at("started_monotonic_ms").get<int64_t>() == 3000);
            IM_CHECK(WaitForCondition(ctx, [&] { return snapshot().value("screen_after_pulse", false); }, 5));
            ReviewScreenshot(ctx, "live-gles-locate-restored");
            IM_CHECK(ComboDiscovered(ctx, "##live-view", "Solid"));
            ctx->ItemClick("Apply");
            IM_CHECK(WaitForCondition(ctx, [&] { return snapshot().value("action", "").find("Active:") == 0; }, 15));
            ctx->ItemClick("Revert");
            IM_CHECK(WaitForCondition(ctx, [&] { return snapshot().value("action", "").find("Restored") == 0; }, 15));
            IM_CHECK(!ctx->ItemExists("Dismiss"));
            const auto logs = Log::Instance().RecentRecords();
            IM_CHECK(std::any_of(logs.begin(), logs.end(), [](const auto& record) {
                return record.category == "live" && record.message == "Restored the previous rule set.";
            }));
            const bool fixture = query == "texture batch left";
            const std::string sourceEdit = fixture ? "\n    color.rgb = color.bgr;\n" :
                query == "f84981f7d85a965b" ? "\n    out_Target0.rgb = mix(out_Target0.rgb, vec3(0.0, 0.0, 1.0), 0.6);\n" : "";
            if (!sourceEdit.empty()) {
                IM_CHECK(ComboDiscovered(ctx, "##live-view", "Custom stage"));
                ImGuiWindow* source = nullptr;
                for (auto* window : GImGui->Windows)
                    if (window->Active && std::string(window->Name).rfind("Shader/live-source-editor", 0) == 0) source = window;
                IM_CHECK(source != nullptr);
                auto submit = [&](const std::string& shader) {
                    ctx->MouseMoveToPos(source->InnerRect.GetCenter());
                    ctx->MouseClick();
                    ctx->KeyPress(kShortcutModifier | ImGuiKey_A);
                    ctx->KeyChars(shader.c_str());
                    ctx->Yield(3);
                    ctx->ItemClick("Apply");
                };
                auto edited = program.at("original").value("fragment", "");
                const auto main = edited.find("void main(");
                IM_CHECK(main != std::string::npos);
                // Keep the original stage body and reflected interface; change only RGB.
                edited.replace(main, sizeof("void main") - 1, "void live_acceptance_original_main");
                edited += "\nvoid main() { live_acceptance_original_main();" + sourceEdit + "}\n";
                submit(edited);
                IM_CHECK(WaitForCondition(ctx, [&] { return snapshot().value("action", "").find("Active:") == 0; }, 15));
                ReviewScreenshot(ctx, "live-gles-custom-active");
                ctx->ItemClick("Revert");
                IM_CHECK(WaitForCondition(ctx, [&] { return snapshot().value("action", "").find("Restored") == 0; }, 15));
                submit("#version 300 es\nvoid main( invalid");
                IM_CHECK(WaitForCondition(ctx, [&] { return snapshot().value("action", "").find("Driver / compatibility error:") == 0; }, 15));
                IM_CHECK(snapshot().at("status").at("owned_edit").value("replacement_draws", uint64_t{0}) == 0);
                ReviewScreenshot(ctx, "live-gles-invalid-draft");
                ctx->ItemClick("Revert");
                IM_CHECK(WaitForCondition(ctx, [&] { return snapshot().value("action", "").find("Restored") == 0; }, 15));
            }
            ctx->SetRef("//Events");
            ctx->ItemClick("##live-auto-solid");
            IM_CHECK(snapshot().value("auto_solid", false));
            // Filter to a different resolved row, then back to the known live target.
            const auto selectIdentity = [&](const std::string& identity) {
                ctx->ItemInputValue("##live-program-search", identity.c_str());
                ctx->ItemClick(("**/" + identity).c_str());
            };
            std::string other;
            const auto recent = snapshot().at("programs");
            for (const auto& row : recent) {
                const auto identity = row.value("identity", "");
                if (!identity.empty() && identity != target && row.value("identity_resolved", false) &&
                    !row.value("retired", false) && row.value("sample_count", 0u)) { other = identity; break; }
            }
            IM_CHECK(!other.empty());
            const auto hasSolid = [&](const std::string& identity) {
                const auto s = snapshot();
                const auto rules = s.at("status").value("rules", gfx::Json::array());
                return s.value("auto_solid_owned", false) && rules.size() == 1 &&
                    rules[0].value("view", "") == "solid" && rules[0].value("identity", "") == identity;
            };
            selectIdentity(other);
            IM_CHECK(tableLocked());
            IM_CHECK(WaitForCondition(ctx, [&] { return hasSolid(other) && !tableLocked(); }, 20));
            selectIdentity(target);
            IM_CHECK(WaitForCondition(ctx, [&] { return hasSolid(target); }, 20));
            ctx->ItemClick("##live-auto-solid");
            IM_CHECK(WaitForCondition(ctx, [&] {
                const auto s = snapshot();
                return !s.value("auto_solid_owned", true) && s.at("status").at("rules").empty();
            }, 15));
            ctx->ItemClick("##live-phone");
            IM_CHECK(!w.LiveInspectionOpenForTests());
            IM_CHECK(!w.LiveInjectionBusy());
        };
    }

    // Article shots of Live injection in action, captured from the GUI's own framebuffer so no
    // other window can appear in them. Enabled only when a review folder is named.
    if (std::getenv("GFXRECON_GUI_LIVE_SESSION") && std::getenv("GFXRECON_GUI_ARTICLE_DIR")) {
        t = IM_REGISTER_TEST(engine, "live-gles", "live injection article shots");
        t->UserData = app;
        t->TestFunc = [](ImGuiTestContext* ctx) {
            auto& w = static_cast<App*>(ctx->Test->UserData)->Workspace();
            auto snapshot = [&] { return w.LiveInspectionSnapshotForTests(); };
            // 1. Nothing attached: the File menu entry is available.
            IM_CHECK(!w.LiveInjectionBusy());
            ctx->MenuAction(ImGuiTestAction_Open, "//##MainMenuBar/File");
            ctx->Yield(3);
            ReviewScreenshot(ctx, "01-live-injection-menu-available");
            // 2. The dialog, with its two choices, Attach selected.
            ctx->MenuClick("//##MainMenuBar/File/Live injection...");
            ctx->SetRef("//Live injection");
            ctx->Yield(6);
            ReviewScreenshot(ctx, "02-live-injection-dialog-attach");
            // 3. The launch choice: phone and app to inject.
            ctx->ItemClick("Launch an app with the agent");
            ctx->Yield(6);
            ReviewScreenshot(ctx, "03-live-injection-dialog-launch");
            // 4. Back to attach, and attach the running session.
            ctx->ItemClick("Attach to a running session");
            ctx->Yield(3);
            ctx->ItemClick("##live-session-path");
            ctx->KeyChars(std::getenv("GFXRECON_GUI_LIVE_SESSION"));
            ctx->ItemClick("Attach");
            IM_CHECK(WaitForCondition(ctx, [&] { return snapshot().value("complete", false); }, 60));
            // 5. The live view: the device stream and the Inputs sidebar.
            ImGui::SetWindowFocus("Image");
            ctx->Yield(5);
            IM_CHECK(WaitForCondition(ctx, [&] { return snapshot().value("screen_samples", 0u) >= 3; }, 20));
            ctx->SetRef("//Image");
            ReviewScreenshot(ctx, "04-live-inspection-image");
            // 6. Events: the program table.
            ImGui::SetWindowFocus("Events");
            ctx->Yield(5);
            ctx->SetRef("//Events");
            ReviewScreenshot(ctx, "05-live-inspection-events");
            // 7. A program selected, with its shader open. The search box narrows the table to
            // the rows sharing this program's fragment digest, so the wanted row is on screen.
            const auto rows = snapshot().at("programs");
            std::string target, digest;
            uint64_t mostDraws = 0;
            for (const auto& row : rows)
                if (row.value("identity_resolved", false) && !row.value("retired", false) && row.value("draws", uint64_t{0}) > mostDraws) {
                    mostDraws = row.value("draws", uint64_t{0});
                    target = row.value("identity", "");
                    digest = row.value("fragment_digest", "");
                }
            IM_CHECK(!target.empty() && !digest.empty());
            ImGui::SetWindowFocus("Events");
            ctx->Yield(4);
            ctx->SetRef("//Events");
            ctx->ItemClick("##live-program-search");
            ctx->KeyChars(digest.c_str());
            ctx->KeyPress(ImGuiKey_Enter);
            ctx->Yield(4);
            ctx->ItemClick(("**/" + target).c_str());
            IM_CHECK(WaitForCondition(ctx, [&] { return snapshot().value("program", gfx::Json()).is_object(); }, 20));
            ImGui::SetWindowFocus("Shader");
            ctx->Yield(5);
            ctx->SetRef("//Shader");
            ReviewScreenshot(ctx, "06-live-inspection-shader");
            // 8. Attach is greyed out while the session is attached.
            IM_CHECK(w.LiveInjectionBusy());
            // 9. Detach with the Events phone button; the entry comes back.
            ctx->SetRef("//Events");
            ctx->ItemClick("##live-phone");
            IM_CHECK(!w.LiveInspectionOpenForTests());
            IM_CHECK(!w.LiveInjectionBusy());
        };
    }


    // Program ID with the deterministic colours and the batch pages, on the live session.
    if (std::getenv("GFXRECON_GUI_LIVE_SESSION") && std::getenv("GFXRECON_GUI_ARTICLE_DIR")) {
        t = IM_REGISTER_TEST(engine, "live-gles", "program id pages and colours");
        t->UserData = app;
        t->TestFunc = [](ImGuiTestContext* ctx) {
            auto& w = static_cast<App*>(ctx->Test->UserData)->Workspace();
            auto snapshot = [&] { return w.LiveInspectionSnapshotForTests(); };
            ctx->MenuClick("//##MainMenuBar/File/Live injection...");
            ctx->SetRef("//Live injection");
            ctx->Yield(4);
            ctx->ItemClick("##live-session-path");
            ctx->KeyChars(std::getenv("GFXRECON_GUI_LIVE_SESSION"));
            ctx->ItemClick("Attach");
            IM_CHECK(WaitForCondition(ctx, [&] { return snapshot().value("complete", false); }, 60));
            ctx->SetRef("//Events");
            // Choose the base-pass target from the observed ones; the first non-default is the scene.
            ctx->ItemClick("##live-program-id-scope");
            ctx->Yield(2);
            ImGuiTestItemList items;
            ctx->GatherItems(&items, "//$FOCUSED", -1);
            ImGuiID scene = 0;
            unsigned long long busiest = 0;
            for (const auto& item : items) {
                // The label is "FBO <name> · <draws> draws". Take the non-default target with the
                // most draws, so the session has more than one batch to page through.
                const std::string label = item.DebugLabel;
                int fbo = 0;
                if (std::sscanf(label.c_str(), "FBO %d", &fbo) != 1 || fbo == 0) continue;
                const auto end = label.find(" draws");
                if (end == std::string::npos) continue;
                size_t begin = end;
                while (begin > 0 && std::isdigit(static_cast<unsigned char>(label[begin - 1]))) --begin;
                const auto draws = std::strtoull(label.substr(begin, end - begin).c_str(), nullptr, 10);
                if (draws > busiest) { busiest = draws; scene = item.ID; }
            }
            IM_CHECK(scene != 0);
            ctx->ItemClick(scene);
            ctx->Yield(3);
            IM_CHECK(snapshot().value("auto_solid", false));
            ctx->ItemClick("##live-program-id");
            IM_CHECK(WaitForCondition(ctx, [&] { return snapshot().value("overlay_owned", false); }, 20));
            IM_CHECK(!snapshot().value("auto_solid", true));
            IM_CHECK((ctx->ItemInfo("##live-auto-solid").ItemFlags & ImGuiItemFlags_Disabled) != 0);
            const auto first = snapshot();
            const auto pages = first.value("overlay_pages", size_t{0});
            IM_CHECK(pages >= 1);
            IM_CHECK(first.value("overlay_page", size_t{1}) == 0);
            auto slots = first.at("overlay_slots").get<std::vector<unsigned>>();
            IM_CHECK(!slots.empty() && slots.size() <= 32);
            bool unique = true;
            for (size_t i = 0; i < slots.size(); ++i)
                for (size_t j = i + 1; j < slots.size(); ++j)
                    if (slots[i] == slots[j]) unique = false;
            IM_CHECK(unique);
            ReviewScreenshot(ctx, "07-program-id-page-1");
            if (pages > 1) {
                // The next page replaces the palette, so no program keeps its slot.
                ctx->ItemClick("##live-program-id-next");
                IM_CHECK(WaitForCondition(ctx, [&] { return snapshot().value("overlay_page", size_t{0}) == 1; }, 20));
                IM_CHECK(WaitForCondition(ctx, [&] {
                    const auto now = snapshot().at("overlay_slots").get<std::vector<unsigned>>();
                    return !now.empty() && now != slots;
                }, 20));
                ReviewScreenshot(ctx, "08-program-id-page-2");
                ctx->ItemClick("##live-program-id-prev");
                IM_CHECK(WaitForCondition(ctx, [&] { return snapshot().value("overlay_page", size_t{1}) == 0; }, 20));
                IM_CHECK(WaitForCondition(ctx, [&] { return snapshot().at("overlay_slots").get<std::vector<unsigned>>() == slots; }, 20));
            }
            // Sorting by colour must not change the selection.
            const auto before = snapshot().value("selected", "");
            ImGuiTestItemList headers;
            ctx->GatherItems(&headers, "//Events", -1);
            bool clicked = false;
            for (const auto& item : headers)
                if (std::strcmp(item.DebugLabel, "Colour") == 0) { ctx->ItemClick(item.ID); ctx->Yield(3); clicked = true; break; }
            IM_CHECK(clicked);
            IM_CHECK(snapshot().value("selected", "") == before);
            ReviewScreenshot(ctx, "09-program-id-sorted-by-colour");
            // Hovering the video feed reads out the pixel and the closest Program ID colour.
            ImGui::SetWindowFocus("Image");
            ctx->Yield(4);
            ctx->SetRef("//Image");
            IM_CHECK(WaitForCondition(ctx, [&] { return snapshot().value("screen_samples", 0u) >= 3; }, 20));
            const ImGuiWindow* screen = ctx->WindowInfo("//Image/live-screen").Window;
            IM_CHECK(screen != nullptr);
            if (screen) {
                // Sample a few points across the feed; each must produce a readout with a match.
                int withMatch = 0;
                for (const float fx : {0.25f, 0.5f, 0.75f}) for (const float fy : {0.35f, 0.65f}) {
                    const ImVec2 at(screen->InnerRect.Min.x + screen->InnerRect.GetWidth() * fx,
                                    screen->InnerRect.Min.y + screen->InnerRect.GetHeight() * fy);
                    ctx->MouseMoveToPos(at);
                    ctx->Yield(4);
                    // The readout is a tooltip window; its text is what the user sees.
                    ImGuiWindow* tip = nullptr;
                    for (ImGuiWindow* window : GImGui->Windows)
                        if (window->Active && (window->Flags & ImGuiWindowFlags_Tooltip)) tip = window;
                    if (tip && std::string(tip->Name).find("##") == 0) { ++withMatch; break; }
                }
                // A tooltip window is open over the feed.
                IM_CHECK(withMatch >= 1);
                ReviewScreenshot(ctx, "10-hover-pixel-readout");
            }
            // Stop Program ID. The reference moved to the Image panel for the hover step.
            ImGui::SetWindowFocus("Events");
            ctx->Yield(4);
            ctx->SetRef("//Events");
            ctx->ItemClick("##live-program-id");
            IM_CHECK(WaitForCondition(ctx, [&] { return !snapshot().value("overlay_owned", false); }, 20));
            IM_CHECK(!snapshot().value("auto_solid", true));
            ImGui::SetWindowFocus("Image");
            ctx->Yield(4);
            const ImGuiWindow* plainScreen = ctx->WindowInfo("//Image/live-screen").Window;
            IM_CHECK(plainScreen != nullptr);
            const auto* image = w.LiveInspectionScreenForTests();
            IM_CHECK(image && image->Width() > 0 && image->Height() > 0);
            const float fit = std::min(plainScreen->WorkRect.GetWidth() / image->Width(),
                                       plainScreen->WorkRect.GetHeight() / image->Height());
            ctx->MouseMoveToPos(ImVec2(plainScreen->WorkRect.GetCenter().x, plainScreen->WorkRect.Min.y + fit * image->Height() * .5f));
            ctx->Yield(4);
            const auto pixelTip = VisibleUiText(ctx);
            IM_CHECK(pixelTip.find("RGB ") != std::string::npos);
            IM_CHECK(pixelTip.find("Closest Program ID colour") == std::string::npos);
            IM_CHECK(pixelTip.find("No Program ID replacement draws") == std::string::npos);
            ctx->SetRef("//Events");
            ctx->ItemClick("##live-phone");
            IM_CHECK(!w.LiveInspectionOpenForTests());
        };
    }

    t = IM_REGISTER_TEST(engine, "shell", "about modal opens and closes");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        OpenAboutPopup(); // direct call; menu-path clicking covered by menu test
        ctx->Yield(2);
        ctx->SetRef("About");
        IM_CHECK(ctx->ItemExists("OK"));
        ctx->ItemClick("OK");
        ctx->PopupCloseAll();
    };

    t = IM_REGISTER_TEST(engine, "shell", "File capture opens a non-dockable dialog without device access");
    t->UserData=app;
    t->TestFunc = [](ImGuiTestContext* ctx) {
        auto& workspace=static_cast<App*>(ctx->Test->UserData)->Workspace();workspace.SetCaptureUiFixture({});
        ctx->MenuClick("//##MainMenuBar/File/Capture application...");
        ctx->SetRef("//Capture application"); IM_CHECK(ctx->ItemExists("Launch")&&!ctx->ItemExists("Next"));
        IM_CHECK((ImGui::FindWindowByName("Capture application")->Flags & ImGuiWindowFlags_NoDocking) != 0);
        ctx->Yield(3);const auto width=ImGui::FindWindowByName("Capture application")->Size.x;ctx->Yield(30);
        IM_CHECK(std::abs(ImGui::FindWindowByName("Capture application")->Size.x-width)<1);
        CloseCaptureControls(ctx);
        workspace.ClearCaptureUiFixture();
    };

    t=IM_REGISTER_TEST(engine,"capture-ui","connected device default ignores replay history");t->UserData=app;
    t->TestFunc=[](ImGuiTestContext* ctx){
        auto& workspace=static_cast<App*>(ctx->Test->UserData)->Workspace();
        workspace.SetCaptureUiFixture({{"offline","offline","Offline"},{"phone-a","device","First connected phone"},{"phone-b","device","Second connected phone"}}, {},"phone-b");
        ctx->MenuClick("//##MainMenuBar/File/Capture application...");ctx->SetRef("//Capture application");ctx->Yield(3);
        IM_CHECK(workspace.CaptureSerialForTests()=="phone-a"&&workspace.ReplaySerialForTests()=="phone-b");
        CaptureTargetAction(ctx,workspace,"phone-b");IM_CHECK(workspace.CaptureSerialForTests()=="phone-b");
        workspace.SetReplayDevicesForTests({{"phone-a","device","First"},{"phone-b","device","Second"}});ctx->Yield(3);
        IM_CHECK(workspace.CaptureSerialForTests()=="phone-b");
        workspace.SetReplayDevicesForTests({{"phone-a","device","First"}});ctx->Yield(3);
        IM_CHECK(workspace.CaptureSerialForTests()=="phone-a"&&workspace.ReplaySerialForTests()=="phone-b");
        const auto text=VisibleUiText(ctx);IM_CHECK(text.find("NDK")==std::string::npos&&text.find("Tool paths")==std::string::npos);
        ReviewScreenshot(ctx,"capture-idle");CloseCaptureControls(ctx);workspace.ClearCaptureUiFixture();
    };
    t=IM_REGISTER_TEST(engine,"capture-ui","capture actions stay visible and disabled across session states");t->UserData=app;
    t->TestFunc=[](ImGuiTestContext* ctx){
        auto& workspace=static_cast<App*>(ctx->Test->UserData)->Workspace();
        workspace.SetCaptureUiFixture({{"phone-a","device","Connected"}});workspace.RequestCapture();ctx->Yield(3);ctx->SetRef("//Capture application");
        std::map<std::string,ImVec2> positions;
        for(const auto* label:{"Launch","Capture","End session"}){IM_CHECK(ctx->ItemExists(label));positions[label]=ctx->ItemInfo(label).RectFull.Min;}
        IM_CHECK(!ctx->ItemExists("Stop"));
        IM_CHECK(!ctx->ItemExists("Close app")&&!ctx->ItemExists("Close")&&!ctx->ItemExists("Options"));
        IM_CHECK(ctx->ItemExists("##capture-timing")&&ctx->ItemExists("##capture-arguments"));
        for(const auto phase:{gfx::LivePhase::Starting,gfx::LivePhase::Armed,gfx::LivePhase::Triggering,gfx::LivePhase::Recording,gfx::LivePhase::Stopping,gfx::LivePhase::Retrieving,gfx::LivePhase::Ended,gfx::LivePhase::Failed}){
            gfx::LiveCaptureState state;state.phase=phase;state.gameRunning=true;state.detail="Full session diagnostics remain available in the tooltip.";
            workspace.SetCaptureUiStateForTests(state);ctx->Yield(3);
            for(const auto* label:{"Launch","Capture","End session"}){
                IM_CHECK(ctx->ItemExists(label));const auto position=ctx->ItemInfo(label).RectFull.Min;
                IM_CHECK(std::abs(position.x-positions[label].x)<1&&std::abs(position.y-positions[label].y)<1);
            }
            const auto enabled=[&](const char* label){return (ctx->ItemInfo(label).ItemFlags&ImGuiItemFlags_Disabled)==0;};
            IM_CHECK(enabled("Capture")== (phase==gfx::LivePhase::Armed));
            IM_CHECK(enabled("End session")); // Can still close a running app after ending monitoring.
            if(phase==gfx::LivePhase::Starting){
                ctx->MouseMove("Capture");ctx->SleepNoSkip(ImGui::GetStyle().HoverDelayNormal+.2f,1.0f/60);
                IM_CHECK(VisibleUiText(ctx).find("Available once the app is armed")!=std::string::npos);
                ctx->MouseMoveToPos(ImVec2(20,20));ctx->Yield(3);
            }
            if(phase==gfx::LivePhase::Armed)ReviewScreenshot(ctx,"capture-armed");
            if(phase==gfx::LivePhase::Recording)ReviewScreenshot(ctx,"capture-recording");
        }
        gfx::LiveCaptureState state;state.phase=gfx::LivePhase::Armed;state.gameRunning=true;state.commandPending=true;
        workspace.SetCaptureUiStateForTests(state);ctx->Yield(3);
        IM_CHECK((ctx->ItemInfo("Capture").ItemFlags&ImGuiItemFlags_Disabled)!=0);
        state.endingSession=true;workspace.SetCaptureUiStateForTests(state);ctx->Yield(3);
        IM_CHECK((ctx->ItemInfo("End session").ItemFlags&ImGuiItemFlags_Disabled)!=0);
        IM_CHECK((ctx->ItemInfo("Launch").ItemFlags&ImGuiItemFlags_Disabled)!=0);
        state.commandPending=state.endingSession=false;workspace.SetCaptureUiStateForTests(state);ctx->Yield(3);
        IM_CHECK((ctx->ItemInfo("Capture").ItemFlags&ImGuiItemFlags_Disabled)==0);
        CloseCaptureControls(ctx);workspace.ClearCaptureUiFixture();
    };
    t=IM_REGISTER_TEST(engine,"capture-ui","end session asks yes or no and title bar close leaves capture active");t->UserData=app;
    t->TestFunc=[](ImGuiTestContext* ctx){
        auto& workspace=static_cast<App*>(ctx->Test->UserData)->Workspace();
        workspace.SetCaptureUiFixture({{"phone-a","device","Connected"}});workspace.RequestCapture();ctx->Yield(3);ctx->SetRef("//Capture application");
        gfx::LiveCaptureState state;state.phase=gfx::LivePhase::Armed;state.gameRunning=true;state.detail="Armed";
        workspace.SetCaptureUiStateForTests(state);ctx->Yield(2);ctx->ItemClick("End session");ctx->SetRef("//End session");
        IM_CHECK(ctx->ItemExists("Yes")&&ctx->ItemExists("No"));IM_CHECK(workspace.LiveState()->phase==gfx::LivePhase::Armed);
        ReviewScreenshot(ctx,"capture-end-question");ctx->WindowClose("//End session");ctx->SetRef("//Capture application");
        IM_CHECK(workspace.LiveState()->phase==gfx::LivePhase::Armed&&workspace.LiveState()->gameRunning);
        CloseCaptureControls(ctx);IM_CHECK(workspace.LiveState()->phase==gfx::LivePhase::Armed&&workspace.LiveState()->gameRunning);
        workspace.ClearCaptureUiFixture();
    };
    t=IM_REGISTER_TEST(engine,"capture-ui","missing setup opens focused repair and settings keep environment controls");t->UserData=app;
    t->TestFunc=[](ImGuiTestContext* ctx){
        auto& workspace=static_cast<App*>(ctx->Test->UserData)->Workspace();const auto adb=workspace.ConfiguredTools().at("adb");
        workspace.SetCaptureUiFixture({{"phone-a","device","Connected"}});workspace.ConfigureAdbFixture("");workspace.RequestCapture();ctx->Yield(3);ctx->SetRef("//Capture application");
        IM_CHECK(!ctx->ItemExists("Install replay APK"));ctx->ItemClick("Probe");ctx->Yield(3);ctx->SetRef("//Capture setup");
        IM_CHECK(ctx->ItemExists("Retry")&&ctx->ItemExists("Settings...")&&ctx->ItemExists("Cancel"));
        IM_CHECK(!ctx->ItemExists("Install replay APK"));ReviewScreenshot(ctx,"capture-setup");
        ctx->ItemClick("Settings...");ctx->Yield(4);ctx->SetRef("//Settings");
        IM_CHECK(ctx->ItemExists("**/Capture environment")&&ctx->ItemExists("**/Install replay APK")&&ctx->ItemExists("**/Install test sample"));
        IM_CHECK(ctx->ItemExists("**/adb"));ReviewScreenshot(ctx,"capture-environment");
        ctx->ItemClick("Close");workspace.ConfigureAdbFixture(adb);workspace.ClearCaptureUiFixture();
    };
    if(std::getenv("GFXRECON_GUI_CAPTURE_PROBE_SERIAL")){
        t=IM_REGISTER_TEST(engine,"capture-device","connected phone is selected and probed in compact controls");t->UserData=app;
        t->TestFunc=[](ImGuiTestContext* ctx){
            auto& workspace=static_cast<App*>(ctx->Test->UserData)->Workspace();
            const auto history=workspace.ReplaySerialForTests();
            ctx->MenuClick("//##MainMenuBar/File/Capture application...");WaitForWorkspace(ctx,workspace);ctx->SetRef("//Capture application");
            const auto connectedDeadline=std::chrono::steady_clock::now()+std::chrono::seconds(15);
            while(workspace.CaptureSerialForTests()!=std::getenv("GFXRECON_GUI_CAPTURE_PROBE_SERIAL")&&std::chrono::steady_clock::now()<connectedDeadline){
                ctx->Yield();std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            WaitForWorkspace(ctx,workspace);
            IM_CHECK(workspace.CaptureSerialForTests()==std::getenv("GFXRECON_GUI_CAPTURE_PROBE_SERIAL"));
            IM_CHECK(workspace.ReplaySerialForTests()==history);
            ctx->ItemClick("Probe");WaitForWorkspace(ctx,workspace);
            IM_CHECK(workspace.Status()=="Capture setup ready.");
            IM_CHECK(ctx->ItemExists("Launch")&&ctx->ItemExists("Capture")&&!ctx->ItemExists("Next"));
            ReviewScreenshot(ctx,"capture-device");CloseCaptureControls(ctx);
        };
    }

    t = IM_REGISTER_TEST(engine, "replay-policy", "memory translation setting persists"); t->UserData = app;
    t->TestFunc = [](ImGuiTestContext* ctx) {
        auto& workspace = static_cast<App*>(ctx->Test->UserData)->Workspace(); WaitForWorkspace(ctx, workspace);
        const auto original = workspace.MemoryTranslation();
        ctx->MenuClick("//##MainMenuBar/File/Settings..."); ctx->SetRef("//Settings");
        WaitForWorkspace(ctx,workspace);
        IM_CHECK(ctx->ItemExists(SettingsItem(ctx,"Memory translation")));
        SettingsCombo(ctx,"Memory translation/Remap"); ctx->Yield(2);
        IM_CHECK(workspace.MemoryTranslation() == "remap");
        std::ifstream saved(std::filesystem::u8path(ExeDirectory()) / "test-state/gfxrecon_preferences.json");
        IM_CHECK(gfx::Json::parse(saved).at("memory_translation") == "remap");
        const std::map<std::string, std::string> labels{{"default","Default"},{"none","None"},{"remap","Remap"},{"realign","Realign"},{"rebind","Rebind"}};
        SettingsCombo(ctx,("Memory translation/" + labels.at(original)).c_str());
        IM_CHECK(workspace.MemoryTranslation() == original);
        ReviewScreenshot(ctx, "settings-dialog"); ctx->ItemClick("Close");
    };

    t = IM_REGISTER_TEST(engine, "shell", "theme switch applies");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        const int original = CurrentThemeIndex();
        int next = (CurrentThemeIndex() + 1) % (int)kThemesCount;
        ctx->MenuClick("//##MainMenuBar/File/Settings...");
        ctx->SetRef("//Settings");
        char label[128];
        std::snprintf(label, sizeof(label), "Theme/%s", kThemes[next].displayName);
        SettingsCombo(ctx,label);
        IM_CHECK_EQ(CurrentThemeIndex(), next);
        std::snprintf(label, sizeof(label), "Theme/%s", kThemes[original].displayName);
        SettingsCombo(ctx,label);
        ctx->ItemClick("Close");
    };

    t = IM_REGISTER_TEST(engine, "shell", "default workspace keeps primary panels visible separately");
    t->UserData = app;
    t->TestFunc = [](ImGuiTestContext* ctx) {
        auto* app = static_cast<App*>(ctx->Test->UserData);
        app->RequestDefaultLayout();
        ctx->Yield(4);
        const char* panels[] = {"Events", "Pipeline", "Shader", "Image", "Resources", "Frames", "Console"};
        std::vector<ImGuiID> docks;
        for (const auto* name : panels) {
            auto* window = ImGui::FindWindowByName(name);
            IM_CHECK(window != nullptr);
            IM_CHECK(window->DockId != 0);
            IM_CHECK(window->Size.x > 120 && window->Size.y > 70);
            docks.push_back(window->DockId);
        }
        auto* events = ImGui::FindWindowByName("Events");
        auto* shader = ImGui::FindWindowByName("Shader");
        auto* image = ImGui::FindWindowByName("Image");
        auto* pipeline = ImGui::FindWindowByName("Pipeline");
        IM_CHECK(events->Pos.x < pipeline->Pos.x);
        IM_CHECK_EQ(pipeline->DockId,image->DockId);
        IM_CHECK(image->Size.x>events->Size.x*2);
        IM_CHECK_EQ(shader->DockId, image->DockId);
        IM_CHECK_EQ(ImGui::FindWindowByName("Resources")->DockId, image->DockId);
        IM_CHECK_EQ(ImGui::FindWindowByName("Frames")->DockId, ImGui::FindWindowByName("Console")->DockId);
        IM_CHECK(ImGui::FindWindowByName("Frames")->DockTabIsVisible);
        IM_CHECK(!ImGui::FindWindowByName("Console")->DockTabIsVisible);
        ImGui::SetWindowFocus("Console");ctx->Yield(4);
        IM_CHECK(ImGui::FindWindowByName("Console")->DockTabIsVisible);
        ctx->Yield(4);IM_CHECK(ImGui::FindWindowByName("Console")->DockTabIsVisible);
        app->RequestDefaultLayout();ctx->Yield(4);
        IM_CHECK(ImGui::FindWindowByName("Frames")->DockTabIsVisible);
        IM_CHECK(ImGui::FindWindowByName("Jobs") == nullptr || !ImGui::FindWindowByName("Jobs")->Active);
        auto* legacyCapture = ImGui::FindWindowByName("Capture & Tools");
        IM_CHECK(legacyCapture == nullptr || !legacyCapture->Active);
        IM_CHECK(ImGui::FindWindowByName("Frames")->Pos.y > events->Pos.y);
        IM_CHECK(ImGui::FindWindowByName("Console")->Pos.y > events->Pos.y);
        ctx->SetRef("//##dockspace-host"); IM_CHECK(!ctx->ItemExists("Open capture..."));
        IM_CHECK_EQ(Settings{}.themeIndex, 0);
        IM_CHECK_EQ(std::string(kThemes[0].displayName), std::string("Programmer"));
    };

    t = IM_REGISTER_TEST(engine, "shell", "console receives logged message");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        LOGI("test") << "console-smoke-marker";
        ctx->Yield(2);
        bool found = false;
        for (const LogRecord& r : Log::Instance().RecentRecords())
            if (r.message.find("console-smoke-marker") != std::string::npos)
                found = true;
        IM_CHECK(found);
    };

    t = IM_REGISTER_TEST(engine, "shell", "console follows physical log lines and preserves manual scrolling");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        ctx->WindowFocus("//Console");ctx->Yield(3);ctx->SetRef("//Console");
        ctx->ItemInputValue("##filter","console-scroll-regression");ctx->ItemClick("Clear");
        for(int i=0;i<100;++i)LOGI("test")<<"console-scroll-regression row "<<i;
        ctx->Yield(5);
        auto* log=ctx->WindowInfo("//Console/##log").Window;
        IM_CHECK(log!=nullptr);IM_CHECK(log->ScrollMax.y>0);
        IM_CHECK(std::abs(log->Scroll.y-log->ScrollMax.y)<1);
        const float before=log->ScrollMax.y;
        std::string message="console-scroll-regression multiline";
        for(int i=0;i<60;++i)message+="\r\ncontinuation "+std::to_string(i);
        message+="\n\nlast physical line";
        LOGE("test")<<message;
        ctx->Yield(5);
        IM_CHECK(log->ScrollMax.y-before>ImGui::GetTextLineHeightWithSpacing()*60);
        IM_CHECK(std::abs(log->Scroll.y-log->ScrollMax.y)<1);
        ReviewScreenshot(ctx,"console-multiline-tail");
        ctx->MouseMoveToPos(log->InnerRect.GetCenter());ctx->MouseWheelY(10);ctx->Yield(4);
        const float scrolled=log->Scroll.y;IM_CHECK(scrolled<log->ScrollMax.y-20);
        LOGW("test")<<"console-scroll-regression append while reading\ncontinuation";
        ctx->Yield(4);IM_CHECK(std::abs(log->Scroll.y-scrolled)<1);
        ctx->SetRef("//Console");ctx->ItemClick("Auto-scroll");ctx->ItemClick("Auto-scroll");ctx->Yield(5);
        IM_CHECK(std::abs(log->Scroll.y-log->ScrollMax.y)<1);
        ctx->ItemClick("Clear");ctx->Yield(4);IM_CHECK_EQ(log->ScrollMax.y,0.0f);
        ctx->ItemInputValue("##filter","");
    };

    t = IM_REGISTER_TEST(engine,"shell","problem dialogs queue complete messages and stay dismissed");t->UserData=app;
    t->TestFunc=[](ImGuiTestContext* ctx){
        auto& w=static_cast<App*>(ctx->Test->UserData)->Workspace();
        std::string message="First problem line";
        for(int i=0;i<60;++i)message+="\nProblem detail "+std::to_string(i);
        message+="\nLast problem line";
        w.ReportProblem("Replay unavailable",message,"dialog-regression");
        w.ReportProblem("Replay unavailable",message,"dialog-regression");
        w.ReportProblem("Image unavailable","Second queued problem");ctx->Yield(4);
        ctx->SetRef("//Problem");IM_CHECK(ctx->ItemExists("OK"));
        IM_CHECK(!ctx->ItemExists("Cancel")&&!ctx->ItemExists("Close"));
        auto* details=ctx->WindowInfo("//Problem/problem-message").Window;
        IM_CHECK(details!=nullptr&&details->ScrollMax.y>0);
        IM_CHECK(VisibleUiText(ctx).find("First problem line")!=std::string::npos);
        details->ScrollTarget.y=details->ScrollMax.y;details->ScrollTargetCenterRatio.y=0;ctx->Yield(3);
        IM_CHECK(VisibleUiText(ctx).find("Last problem line")!=std::string::npos);
        ReviewScreenshot(ctx,"problem-dialog-multiline");
        ctx->ItemClick("OK");ctx->Yield(4);ctx->SetRef("//Problem");
        IM_CHECK(VisibleUiText(ctx).find("Second queued problem")!=std::string::npos);
        ctx->ItemClick("OK");ctx->Yield(10);
        w.ReportProblem("Replay unavailable",message,"dialog-regression");ctx->Yield(5);
        IM_CHECK(ImGui::GetTopMostPopupModal()==nullptr);
        const auto capture=w.CurrentCapture();
        w.Open((std::filesystem::temp_directory_path()/"gfxrecon-missing-capture-for-dialog.gfxr").u8string());WaitForWorkspace(ctx,w);
        IM_CHECK(w.CurrentCapture()==capture);ctx->SetRef("//Problem");IM_CHECK(ctx->ItemExists("OK"));ctx->ItemClick("OK");ctx->Yield(3);
        IM_CHECK(ImGui::GetTopMostPopupModal()==nullptr);
        w.ReportProblem("Replay unavailable","Panel switch must not reopen a problem");ctx->Yield(3);
        ctx->SetRef("//Problem");IM_CHECK(ctx->ItemExists("OK"));
        auto* pipeline=ImGui::FindWindowByName("Pipeline");
        IM_CHECK(pipeline!=nullptr&&pipeline->DockNode!=nullptr&&pipeline->DockNode->TabBar!=nullptr);
        if(!pipeline||!pipeline->DockNode||!pipeline->DockNode->TabBar)return;
        const auto* tab=ImGui::TabBarFindTabByID(pipeline->DockNode->TabBar,pipeline->TabId);IM_CHECK(tab!=nullptr);if(!tab)return;
        const auto& bar=pipeline->DockNode->TabBar->BarRect;
        ctx->MouseMoveToPos(ImVec2(bar.Min.x+tab->Offset+tab->Width*.5f,bar.GetCenter().y));ctx->MouseClick(0);ctx->Yield(5);ctx->SetRef("//Problem");IM_CHECK(ctx->ItemExists("OK"));
        ImGui::CloseCurrentPopup();ctx->Yield(4);ctx->SetRef("//Problem");IM_CHECK(ctx->ItemExists("OK"));
        ctx->ItemClick("OK");ctx->Yield(3);IM_CHECK(ImGui::GetTopMostPopupModal()==nullptr);
    };

    t = IM_REGISTER_TEST(engine,"shell","problem nested in settings preserves settings after dismissal");t->UserData=app;
    t->TestFunc=[](ImGuiTestContext* ctx){
        auto& w=static_cast<App*>(ctx->Test->UserData)->Workspace();
        ctx->MenuClick("//##MainMenuBar/File/Settings...");ctx->Yield(3);
        ctx->SetRef("//Settings");IM_CHECK(ctx->ItemExists("Close"));
        w.ReportProblem("Tool unavailable","A problem while settings are open");ctx->Yield(4);
        ctx->SetRef("//Problem");IM_CHECK(ctx->ItemExists("OK"));ctx->ItemClick("OK");ctx->Yield(4);
        const auto* modal=ImGui::GetTopMostPopupModal();
        IM_CHECK(modal!=nullptr&&std::string_view(modal->Name)=="Settings");
        ctx->SetRef("//Settings");IM_CHECK(ctx->ItemExists("Close"));ctx->ItemClick("Close");ctx->Yield(3);
        IM_CHECK(ImGui::GetTopMostPopupModal()==nullptr);
    };

    t=IM_REGISTER_TEST(engine,"inspection","unsupported draw visualization reports a dialog and restores original mode");t->UserData=app;
    t->TestFunc=[](ImGuiTestContext* ctx){
        auto& w=static_cast<App*>(ctx->Test->UserData)->Workspace();
        w.SetReplayMode(gfx::ReplayMode::Local);
        w.Open((std::filesystem::current_path()/"samples/windows-triangle.gfxr").u8string());WaitForWorkspace(ctx,w);
        w.SelectExecution(0,true);WaitForWorkspace(ctx,w);ctx->WindowFocus("//Image");ctx->Yield(3);
        const int width=w.SelectedImage().Width();IM_CHECK(width>0);
        w.SetDrawDiagnosticErrorForTests(2,"Draw visualization unavailable: The replay device does not support fillModeNonSolid.");
        w.SetDrawVisualization(2);ctx->Yield(5);IM_CHECK_EQ(w.DrawVisualization(),0);
        IM_CHECK_EQ(w.SelectedImage().Width(),width);ctx->SetRef("//Problem");IM_CHECK(ctx->ItemExists("OK"));
        IM_CHECK(VisibleUiText(ctx).find("fillModeNonSolid")!=std::string::npos);
        ReviewScreenshot(ctx,"draw-visualization-problem");ctx->ItemClick("OK");ctx->Yield(10);
        IM_CHECK(ImGui::GetTopMostPopupModal()==nullptr);IM_CHECK_EQ(w.DrawVisualization(),0);
    };

    t = IM_REGISTER_TEST(engine, "shell", "Open shortcut dispatches the file picker");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        static int dialogCalls = 0;
        dialogCalls = 0;
        SetOpenDialogOverrideForTests([](const char*, const char*) -> std::optional<std::string> {
            ++dialogCalls;
            return std::nullopt;
        });
        struct ResetDialog { ~ResetDialog() { SetOpenDialogOverrideForTests(nullptr); } } reset;

        // On macOS the test engine treats logical Super as physical Control.
        ctx->KeyPress(ImGuiMod_Super | ImGuiKey_O);
        IM_CHECK_EQ(dialogCalls, 0);
        ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_O);
        IM_CHECK_EQ(dialogCalls, 1);
    };

    t = IM_REGISTER_TEST(engine, "shell", "palette shortcut filters and dispatches settings");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        ctx->KeyPress(ImGuiMod_Super | ImGuiKey_P);
        ctx->SetRef("//Command Palette");
        IM_CHECK(!ctx->ItemExists("##filter"));
        ctx->KeyPress(kShortcutModifier | ImGuiKey_P);
        ctx->SetRef("//Command Palette");
        IM_CHECK(ctx->ItemExists("##filter"));
        // The filter receives focus on opening and matches without case sensitivity.
        ctx->KeyChars("sEtTiNgS");
        ctx->KeyPress(ImGuiKey_Enter);
        ctx->Yield(2);
        IM_CHECK(!ctx->ItemExists("##filter"));
        ctx->SetRef("//Settings");
        IM_CHECK(ctx->ItemExists("Close"));
        const auto* settings=ImGui::FindWindowByName("Settings");IM_CHECK(settings!=nullptr);
        IM_CHECK((settings->Flags&ImGuiWindowFlags_Modal)!=0);IM_CHECK((settings->Flags&ImGuiWindowFlags_NoDocking)!=0);IM_CHECK(settings->DockNode==nullptr);
        ctx->ItemClick("Close");

        ctx->KeyPress(kShortcutModifier | ImGuiKey_P);
        ctx->SetRef("//Command Palette");
        IM_CHECK(ctx->ItemExists("##filter"));
        ctx->KeyPress(kShortcutModifier | ImGuiKey_P);
        IM_CHECK(!ctx->ItemExists("##filter"));
        ctx->MenuClick("//##MainMenuBar/File/Settings...");ctx->Yield(3);ctx->SetRef("//Settings");IM_CHECK(ctx->ItemExists("Close"));
        ReviewScreenshot(ctx,"settings-dialog");ctx->KeyPress(ImGuiKey_Escape);ctx->Yield(3);IM_CHECK(!ctx->ItemExists("Close"));
    };

    t = IM_REGISTER_TEST(engine, "shell", "palette empty results and escape are safe");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        ctx->KeyPress(kShortcutModifier | ImGuiKey_P);
        ctx->SetRef("//Command Palette");
        ctx->KeyChars("no-command-matches-this");
        ctx->KeyPress(ImGuiKey_DownArrow);
        ctx->KeyPress(ImGuiKey_UpArrow);
        ctx->KeyPress(ImGuiKey_Enter);
        IM_CHECK(ctx->ItemExists("##filter"));
        ctx->KeyPress(ImGuiKey_Escape);
        ctx->Yield(2);
        IM_CHECK(!ctx->ItemExists("##filter"));

        // Reopening clears the old filter. Up wraps to Exit; Up again selects About.
        ctx->KeyPress(kShortcutModifier | ImGuiKey_P);
        ctx->KeyPress(ImGuiKey_UpArrow, 2);
        ctx->KeyPress(ImGuiKey_Enter);
        ctx->SetRef("//About");
        IM_CHECK(ctx->ItemExists("OK"));
        ctx->ItemClick("OK");
    };

    t = IM_REGISTER_TEST(engine, "shell", "palette menu entry and mouse dispatch");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        ctx->MenuClick("//##MainMenuBar/File/Command Palette...");
        ctx->SetRef("//Command Palette");
        ctx->ItemClick("##filter");
        ctx->KeyChars("About");
        ctx->SetRef(ctx->WindowInfo("//Command Palette/commands").Window);
        ctx->ItemClick("**/About");
        ctx->SetRef("//About");
        IM_CHECK(ctx->ItemExists("OK"));
        ctx->ItemClick("OK");
    };

#if PLATFORM_MACOS
    RegisterMacTests(engine);
#endif

    t = IM_REGISTER_TEST(engine, "inspection", "JSONL open and linked event selection");
    t->UserData = app;
    t->TestFunc = [](ImGuiTestContext* ctx) {
        auto* app = static_cast<App*>(ctx->Test->UserData);
        const auto file = std::filesystem::temp_directory_path() / "gfxrecon-ui-fixture.jsonl";
        {
            std::ofstream out(file);
            out << R"({"header":{"gfxrecon-version":"fixture"}})" << '\n';
            out << R"({"index":4294967297,"function":{"name":"vkCmdDraw","thread":3,"args":{"commandBuffer":7,"vertexCount":3}}})" << '\n';
            out << R"({"index":4294967298,"function":{"name":"vkQueuePresentKHR","args":{}}})" << '\n';
        }
        app->Workspace().Open(file.u8string());
        WaitForWorkspace(ctx, app->Workspace());
        IM_CHECK(!app->Workspace().Busy());
        IM_CHECK(app->Workspace().CurrentCapture() != nullptr);
        IM_CHECK_EQ(app->Workspace().CurrentCapture()->events.size(), 2);
        IM_CHECK_EQ(app->Workspace().CurrentCapture()->events[0].block, 4294967297ull);
        app->Workspace().SelectEvent(1);
        ctx->Yield(2);
        IM_CHECK_EQ(app->Workspace().SelectedEvent(), 1);
        std::filesystem::remove(file);
    };

#ifdef _WIN32
    t = IM_REGISTER_TEST(engine, "capture", "Windows desktop API selector includes D3D12");
    t->UserData = app;
    t->TestFunc = [](ImGuiTestContext* ctx) {
        auto& workspace = static_cast<App*>(ctx->Test->UserData)->Workspace();
        workspace.SetCaptureUiFixture({});
        workspace.RequestCapture();
        ctx->Yield(3);
        CaptureTargetAction(ctx, workspace, "Local Windows");
        for (const auto* api : {"OpenGL (apitrace)", "Direct3D 12 (GFXReconstruct)", "Vulkan (GFXReconstruct)"}) {
            IM_CHECK(ComboDiscovered(ctx, "##desktop-capture-api", api));
            ctx->SetRef("//Capture application");
        }
        IM_CHECK(ComboDiscovered(ctx, "##desktop-capture-api", "Direct3D 12 (GFXReconstruct)"));
        ctx->SetRef("//Capture application");
        const auto previous = workspace.ConfigureD3D12ToolFixture("");
        ctx->ItemClick("Probe");
        WaitForWorkspace(ctx, workspace);
        const auto error = workspace.CaptureErrorForTests();
        workspace.ConfigureD3D12ToolFixture(previous);
        ctx->SetRef("//Capture setup");
        if (ctx->ItemExists("Cancel")) ctx->ItemClick("Cancel");
        ctx->SetRef("//Capture application");
        IM_CHECK(error.find("d3d12_tools") != std::string::npos);
        CloseCaptureControls(ctx);
        workspace.ClearCaptureUiFixture();
    };

    t = IM_REGISTER_TEST(engine, "capture", "D3D12 finalized capture opens read only");
    t->UserData=app;
    t->TestFunc=[](ImGuiTestContext* ctx){
        namespace fs=std::filesystem;
        auto& w=static_cast<App*>(ctx->Test->UserData)->Workspace();
        struct Reset { gfx::Workspace& owner; ~Reset(){owner.ClearCaptureUiFixture();owner.ClearD3D12CaptureForTests();} } reset{w};
        const auto file=fs::temp_directory_path()/ ("d3d12-gui-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())+".jsonl");
        struct Cleanup{fs::path file;~Cleanup(){std::error_code e;fs::remove(file,e);}} cleanup{file};
        {std::ofstream out(file);out<<R"({"header":{"api":"d3d12"}}
{"index":1,"method":{"object":{"type":"ID3D12Device","handle":1},"name":"CreateGraphicsPipelineState","args":{"ppPipelineState":77,"pDesc":{"VS":{"BytecodeLength":32},"PS":{"BytecodeLength":16},"InputLayout":{"pInputElementDescs":[{"SemanticName":"POSITION","InputSlot":0}]}}}}}
{"index":2,"method":{"object":{"type":"ID3D12Device","handle":1},"name":"CreateCommandList","args":{"ppCommandList":2,"pInitialState":77}}}
{"index":3,"method":{"object":{"type":"ID3D12GraphicsCommandList","handle":2},"name":"IASetPrimitiveTopology","args":{"PrimitiveTopology":"D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST"}}}
{"index":4,"method":{"object":{"type":"ID3D12GraphicsCommandList","handle":2},"name":"DrawInstanced","args":{"VertexCountPerInstance":3,"InstanceCount":1}}}
{"index":5,"method":{"object":{"type":"ID3D12GraphicsCommandList","handle":2},"name":"Close"}}
{"index":6,"method":{"object":{"type":"ID3D12CommandQueue","handle":5},"name":"ExecuteCommandLists","args":{"NumCommandLists":1,"ppCommandLists":[2]}}}
{"index":7,"method":{"object":{"type":"ID3D12Device","handle":1},"name":"CreateComputePipelineState","args":{"ppPipelineState":88,"pDesc":{"CS":{"BytecodeLength":16}}}}}
{"frame":{"marker_type":"EndMarker","frame_number":1}}
)";}
        gfx::LiveCaptureState finished;finished.phase=gfx::LivePhase::Ended;finished.captures={file};
        w.SetCaptureUiFixture({},finished);w.RequestCapture();ctx->Yield(3);
        ctx->SetRef("//Capture application");ctx->ItemClick("**/Open");WaitForWorkspace(ctx,w);
        w.ClearCaptureUiFixture();
        IM_CHECK(w.CurrentCapture()&&w.CurrentCapture()->IsD3D12());
        IM_CHECK_EQ(w.CurrentCapture()->executions.size(),1u);
        IM_CHECK(w.ReplayDeviceLabel().find("Direct3D 12")!=std::string::npos);
        ImGui::SetWindowFocus("Pipeline");ctx->Yield(3);ctx->SetRef("//Pipeline");
        IM_CHECK(ctx->ItemExists("**/HS")&&ctx->ItemExists("**/DS")&&ctx->ItemExists("**/PS"));
        ctx->ItemClick("**/VTX");
        IM_CHECK_EQ(w.PipelineStage(),0);
        IM_CHECK(ctx->ItemExists("**/Mesh")&&ctx->ItemExists("**/Attributes"));
        IM_CHECK(VisibleUiText(ctx).find("POSITION")!=std::string::npos);
        ctx->ItemClick("**/Rasterizer");
        IM_CHECK_EQ(w.PipelineStage(),5);
        IM_CHECK(ctx->ItemExists("**/Viewports"));
        ctx->ItemClick("**/FB");
        IM_CHECK_EQ(w.PipelineStage(),7);
        IM_CHECK(ctx->ItemExists("**/Blend"));
        IM_CHECK(ComboDiscovered(ctx,"##pipeline","88"));
        IM_CHECK_EQ(w.PipelineStage(),8);
        IM_CHECK(VisibleUiText(ctx).find("PSO 88 | CS")!=std::string::npos);
        IM_CHECK(ComboDiscovered(ctx,"##pipeline","Selected execution"));
        ctx->ItemClick("**/VS");
        IM_CHECK_EQ(w.PipelineStage(),1);
        ctx->ItemClick("**/View shader");WaitForWorkspace(ctx,w);
        ImGui::SetWindowFocus("Shader");ctx->Yield(3);ctx->SetRef("//Shader");
        IM_CHECK(w.Editor().IsReadOnly()&&!ctx->ItemExists("Edit")&&!ctx->ItemExists("Apply"));
        IM_CHECK(VisibleUiText(ctx).find("Shader editing and replacement are unavailable for D3D12")!=std::string::npos);
    };

    if (std::getenv("GFXRECON_GUI_D3D12_CITY_CAPTURE")) {
        t=IM_REGISTER_TEST(engine,"integration","D3D12 city inspection");t->UserData=app;
        t->TestFunc=[](ImGuiTestContext* ctx){
            auto& w=static_cast<App*>(ctx->Test->UserData)->Workspace();
            w.Open(std::getenv("GFXRECON_GUI_D3D12_CITY_CAPTURE"));
            IM_CHECK(WaitForCondition(ctx,[&]{return !w.Busy()&&w.CurrentCapture()&&w.CurrentCapture()->IsD3D12()&&w.ThumbnailCount()>0;},60));
            IM_CHECK(w.BaselineImage().Width()>0);
            ReviewScreenshot(ctx,"d3d12-city-frame");
            w.SelectExecution(0,true);
            IM_CHECK(WaitForCondition(ctx,[&]{return !w.Busy()&&w.DisplayedExecution()==0&&!w.Resources().empty();},60));
            IM_CHECK(w.Mesh().InputVertexCount()>0);
            for(const auto* panel:{"Events","Image","Resources","Mesh","Pipeline"}){
                ImGui::SetWindowFocus(panel);ctx->Yield(3);
                if(std::string_view(panel)=="Mesh"){ctx->SetRef("//Mesh");ctx->ItemClick("**/Vertices");ctx->Yield(2);}
                const auto suffix=std::string("d3d12-city-")+panel;ReviewScreenshot(ctx,suffix.c_str());
            }
            ctx->SetRef("//Pipeline");ctx->ItemClick("**/PS");
            IM_CHECK_EQ(w.PipelineStage(),6);
            IM_CHECK(ctx->ItemExists("**/Constant buffers"));
            IM_CHECK(VisibleUiText(ctx).find("Root 0")!=std::string::npos);
            ctx->ItemClick("**/View"); WaitForWorkspace(ctx,w);
            ImGui::SetWindowFocus("Resources");ctx->Yield(3);
            IM_CHECK(VisibleUiText(ctx).find("captured offset")!=std::string::npos);
            ImGui::SetWindowFocus("Pipeline");ctx->Yield(3);ctx->SetRef("//Pipeline");
            ctx->ItemClick("**/FB");
            IM_CHECK_EQ(w.PipelineStage(),7);
            ctx->ItemClick("**/COLOR 0");ctx->Yield(3);
            IM_CHECK(w.SelectedImage().Width()>0);
            ImGui::SetWindowFocus("Pipeline");ctx->Yield(3);ctx->SetRef("//Pipeline");
            ctx->ItemClick("**/VTX");ctx->ItemClick("**/Mesh");ctx->Yield(3);
            const auto* meshWindow=ctx->WindowInfo("//Mesh").Window;
            IM_CHECK(meshWindow&&meshWindow->DockTabIsVisible);
            ImGui::SetWindowFocus("Pipeline");ctx->Yield(3);ctx->SetRef("//Pipeline");
            ctx->ItemClick("**/VS");ctx->ItemClick("**/View shader");WaitForWorkspace(ctx,w);
            ImGui::SetWindowFocus("Shader");ctx->Yield(3);ctx->SetRef("//Shader");
            IM_CHECK(w.Editor().IsReadOnly()&&!ctx->ItemExists("Apply"));
            ReviewScreenshot(ctx,"d3d12-city-Shader");
            const auto& capture=*w.CurrentCapture();
            const auto draw=std::find_if(capture.executions.begin(),capture.executions.end(),[&](const auto& occurrence){return capture.events[occurrence.event].block==141337;});
            IM_CHECK(draw!=capture.executions.end());
            const auto execution=static_cast<int>(draw-capture.executions.begin());
            w.SelectExecution(execution,true);
            WaitForWorkspace(ctx,w);
            IM_CHECK_EQ(w.DisplayedExecution(),execution);
            IM_CHECK_EQ(w.Mesh().InputVertexCount(),1920u);
            ImGui::SetWindowFocus("Mesh");ctx->Yield(3);ctx->SetRef("//Mesh");
            IM_CHECK(ctx->ItemExists("**/Reload mesh")&&ctx->ItemExists("**/Instance"));
            ctx->ItemClick("**/Preview");
            IM_CHECK(VisibleUiText(ctx).find("Choose a captured input")!=std::string::npos);
            IM_CHECK_EQ(w.Mesh().PreviewCenter()[3],0u);
            IM_CHECK(ComboDiscovered(ctx,"**/Position","TEXCOORD0 (slot 16)"));
            IM_CHECK_EQ(w.Mesh().PreviewCenter()[3],255u);
            IM_CHECK(VisibleUiText(ctx).find("640 primitives | Input")!=std::string::npos);
            IM_CHECK_EQ(w.Mesh().ScreenVertexCount(),0u);
            ReviewScreenshot(ctx,"d3d12-city-mesh-input-preview");
            w.SelectExecution(1,true);ctx->Yield(15);w.SelectExecution(0,true);
            WaitForWorkspace(ctx,w);
            IM_CHECK_EQ(w.DisplayedExecution(),0);
            IM_CHECK_EQ(w.SelectedExecution(),0);
        };
    }
    if (std::getenv("GFXRECON_GUI_OPENGL_TRACE") && std::getenv("GFXRECON_GUI_OPENGL_CALL")) {
        t = IM_REGISTER_TEST(engine, "integration", "Windows OpenGL shared pipeline");
        t->UserData = app;
        t->TestFunc = [](ImGuiTestContext* ctx) {
            auto& w = static_cast<App*>(ctx->Test->UserData)->Workspace();
            w.Open(std::getenv("GFXRECON_GUI_OPENGL_TRACE")); WaitForWorkspace(ctx,w);
            IM_CHECK(w.CurrentCapture()&&w.CurrentCapture()->IsDesktopGl());
            const auto& capture=*w.CurrentCapture();
            const auto block=std::strtoull(std::getenv("GFXRECON_GUI_OPENGL_CALL"),nullptr,10);
            const auto draw=std::find_if(capture.executions.begin(),capture.executions.end(),[&](const auto& occurrence){return capture.events[occurrence.event].block==block;});
            IM_CHECK(draw!=capture.executions.end());
            const auto execution=static_cast<int>(draw-capture.executions.begin());
            w.SelectExecution(execution,true);WaitForWorkspace(ctx,w);
            IM_CHECK_EQ(w.DisplayedExecution(),execution);
            ImGui::SetWindowFocus("Pipeline");ctx->Yield(3);ctx->SetRef("//Pipeline");
            ctx->ItemClick("**/FS");
            IM_CHECK_EQ(w.PipelineStage(),6);
            IM_CHECK(ctx->ItemExists("**/View shader"));
        };
    }
    if (std::getenv("GFXRECON_GUI_OPENGL_FIXTURE")) {
        t = IM_REGISTER_TEST(engine, "integration", "Windows OpenGL capture replay and shader edit");
        t->UserData = app;
        t->TestFunc = [](ImGuiTestContext* ctx) {
            std::ifstream input(std::filesystem::u8path(std::getenv("GFXRECON_GUI_OPENGL_FIXTURE")));
            const auto fixture = gfx::Json::parse(input);
            auto& workspace = static_cast<App*>(ctx->Test->UserData)->Workspace();
            ctx->MenuClick("//##MainMenuBar/File/Capture application...");
            CaptureTargetAction(ctx, workspace, "Local Windows");
            IM_CHECK(ComboDiscovered(ctx, "##desktop-capture-api", "OpenGL (apitrace)"));
            ctx->SetRef("//Capture application");
            ctx->ItemInputValue("##capture-executable", fixture.at("executable").get_ref<const std::string&>().c_str());
            ctx->ItemInputValue("##capture-directory", fixture.at("directory").get_ref<const std::string&>().c_str());
            ctx->ItemInputValue("##capture-arguments", fixture.at("arguments").get_ref<const std::string&>().c_str());
            ctx->ItemClick("Launch");
            IM_CHECK(WaitForCondition(ctx, [&] { return workspace.CurrentCapture() && workspace.CurrentCapture()->IsDesktopGl(); }));
            IM_CHECK_EQ(workspace.CurrentCapture()->frames, fixture.at("frames").get<uint32_t>());
            CloseCaptureControls(ctx);
            workspace.SelectFrame(workspace.CurrentCapture()->frames);
            WaitForWorkspace(ctx, workspace);
            IM_CHECK(workspace.BaselineImage().Width() > 0);
            IM_CHECK(workspace.LastReplayTarget().find("Local glretrace") != std::string::npos);

            const auto execution = fixture.at("execution").get<int>();
            workspace.SelectExecution(execution, true);
            WaitForWorkspace(ctx, workspace);
            IM_CHECK_EQ(workspace.DisplayedExecution(), execution);
            IM_CHECK(!workspace.Resources().empty());
            const auto center = [&] {
                const auto& image = workspace.BaselineImage();
                return image.Pixel(image.Width() / 2, image.Height() / 2);
            };
            const auto original = center();
            ImGui::SetWindowFocus("Shader"); ctx->Yield(3);
            ctx->SetRef("//Shader");
            IM_CHECK(ComboDiscovered(ctx, "##shader-stage", "fragment"));
            ctx->SetRef("//Shader");
            const auto source = workspace.Editor().GetText();
            IM_CHECK(source.find("#version") != std::string::npos);
            ctx->ItemClick("Edit");
            auto* editor = EditorWindow();
            IM_CHECK(editor != nullptr);
            ctx->MouseMoveToPos(editor->InnerRect.GetCenter()); ctx->MouseClick();
            ctx->KeyPress(kShortcutModifier | ImGuiKey_A);
            ctx->KeyChars(fixture.at("fragment").get_ref<const std::string&>().c_str()); ctx->Yield(3);
            IM_CHECK(workspace.HasUnsavedEdits());
            ctx->ItemClick("Compile"); WaitForWorkspace(ctx, workspace);
            IM_CHECK(workspace.Status().find("OpenGL candidate compiled and linked") != std::string::npos);
            IM_CHECK(center() == original);
            ctx->ItemClick("Apply"); WaitForWorkspace(ctx, workspace);
            IM_CHECK(workspace.GlesState().at("shader_override").at("applied") == true);
            IM_CHECK(center() != original);
            const auto modified = center();
            workspace.SelectExecution(execution - 1, true); WaitForWorkspace(ctx, workspace);
            workspace.SelectExecution(execution, true); WaitForWorkspace(ctx, workspace);
            IM_CHECK(center() == modified);
            ImGui::SetWindowFocus("Shader"); ctx->Yield(3);
            ctx->SetRef("//Shader"); ctx->ItemClick("Reset shader"); WaitForWorkspace(ctx, workspace);
            IM_CHECK(!workspace.GlesState().contains("effective_program"));
            IM_CHECK(center() == original);
            IM_CHECK(workspace.Editor().GetText() == source);
            IM_CHECK(!workspace.HasUnsavedEdits());
        };
    }
#endif

    const auto desktopFixture = std::getenv("GFXRECON_GUI_TEST_CAPTURE");
    const auto androidFixture = std::getenv("GFXRECON_GUI_ANDROID_CAPTURE");
    const auto captureDeviceFixture = std::getenv("GFXRECON_GUI_CAPTURE_DEVICE");
    const auto windowsCaptureFixture = std::getenv("GFXRECON_GUI_CAPTURE_WINDOWS");
    if (desktopFixture || androidFixture || captureDeviceFixture || windowsCaptureFixture) {
        t = IM_REGISTER_TEST(engine, "integration", "triangle inspect compile apply replay and revert");
        t->UserData = app;
        t->ArgVariant = desktopFixture ? 0 : androidFixture ? 1 : captureDeviceFixture ? 2 : 3;
        t->TestFunc = [](ImGuiTestContext* ctx) {
            auto* app = static_cast<App*>(ctx->Test->UserData);
            auto& workspace = app->Workspace();
            auto wait = [&] {
                WaitForWorkspace(ctx, workspace);
            };
            const bool android = ctx->Test->ArgVariant == 1 || ctx->Test->ArgVariant == 2;
            workspace.SetReplayMode(gfx::ReplayMode::Automatic);
            if (ctx->Test->ArgVariant == 2) {
                ctx->MenuClick("//##MainMenuBar/File/Capture application...");
                ctx->SetRef("//Capture application");
                CaptureTargetAction(ctx,workspace,std::getenv("GFXRECON_GUI_CAPTURE_DEVICE"));
                if (!std::getenv("GFXRECON_GUI_USE_INSTALLED_APKS")) {
                    ctx->ItemClick("Settings");ctx->Yield(3);ctx->SetRef("//Settings");
                    ctx->ItemClick("**/Install replay APK"); wait();
                    IM_CHECK(workspace.Status().find("Replay APK installed on ") != std::string::npos);
                    ctx->ItemClick("**/Install test sample"); wait();
                    IM_CHECK(workspace.Status().find("Sample APK installed on ") != std::string::npos);
                    ctx->ItemClick("Close");ctx->MenuClick("//##MainMenuBar/File/Capture application...");wait();
                }
                ctx->SetRef("//Capture application");ctx->ItemInputValue("##capture-package","com.lunarg.gfxreconstruct.test.test_apps.test_launcher");ctx->ItemInputValue("##capture-arguments","triangle");ctx->ComboClick("##capture-timing/Scheduled");
                const auto previousCapture = workspace.CurrentCapture();
                ctx->ItemInputValue("Frame range", "1000000-1000001");ctx->SetRef("//Capture application");
                ctx->ItemClick("Launch");
                for (int i = 0; i < 1200 && workspace.Busy() && !std::filesystem::exists(workspace.ActiveCaptureSession() / "device-journal.json"); ++i) ctx->Yield();
                IM_CHECK(workspace.Busy());
                workspace.CancelJob(); wait();
                IM_CHECK(!workspace.Busy());
                IM_CHECK(workspace.CurrentCapture() == previousCapture);
                {
                    std::ifstream cancelled(workspace.ActiveCaptureSession() / "device-journal.json");
                    const auto recovered = gfx::Json::parse(cancelled);
                    IM_CHECK(recovered.at("restored").get<bool>());
                }
                ctx->SetRef("//Capture application");ctx->ItemInputValue("Frame range", "1-3");ctx->SetRef("//Capture application");
                ctx->ItemClick("Launch"); wait();
                IM_CHECK(workspace.CurrentCapture() != nullptr);
                IM_CHECK_EQ(workspace.CurrentCapture()->frames, 3);
                const auto journal = workspace.CurrentCapture()->source.parent_path() / "device-journal.json";
                std::ifstream input(journal); const auto state = gfx::Json::parse(input);
                IM_CHECK(state.at("restored").get<bool>());
                IM_CHECK_EQ(state.at("serial").get<std::string>(), std::string(std::getenv("GFXRECON_GUI_CAPTURE_DEVICE")));
                ctx->SetRef("//Capture application"); IM_CHECK(ctx->ItemExists("**/Open")); ctx->ItemClick("**/Open"); wait();
            } else if (ctx->Test->ArgVariant == 3) {
                ctx->MenuClick("//##MainMenuBar/File/Capture application...");
                ctx->SetRef("//Capture application");
                CaptureTargetAction(ctx,workspace,"Local Windows");
                ctx->ItemInputValue("##capture-executable", std::getenv("GFXRECON_GUI_CAPTURE_WINDOWS"));
                ctx->SetRef("//Capture application");
                ctx->ItemInputValue("##capture-arguments", "triangle");
                ctx->ItemInputValue("##capture-directory", std::getenv("GFXRECON_GUI_CAPTURE_WORKDIR"));
                ctx->ComboClick("##capture-timing/Scheduled");
                ctx->ItemInputValue("Frame range", "1-3");ctx->SetRef("//Capture application");
                ctx->ItemClick("Launch"); wait();
                IM_CHECK(workspace.CurrentCapture() != nullptr);
                IM_CHECK_EQ(workspace.CurrentCapture()->frames, 3);
                ctx->SetRef("//Capture application"); ctx->ItemClick("**/Open"); wait();
            } else {
                workspace.Open(std::getenv(android ? "GFXRECON_GUI_ANDROID_CAPTURE" : "GFXRECON_GUI_TEST_CAPTURE")); wait();
            }
            IM_CHECK(!workspace.Busy());
            IM_CHECK(workspace.CurrentCapture() != nullptr);
            IM_CHECK(workspace.CurrentCapture()->executions.size() >= 1);
            IM_CHECK_EQ(workspace.CurrentCapture()->android, android);
            IM_CHECK_EQ(workspace.SelectedFrame(), 1u);
            IM_CHECK(workspace.BaselineImage().Width() > 0);
            IM_CHECK_EQ(workspace.ThumbnailCount(), 1u);
            ctx->Yield(60);
            IM_CHECK(!workspace.Busy()); IM_CHECK(!workspace.HasPendingWork());
            IM_CHECK_EQ(workspace.ThumbnailCount(), 1u);
            ClickFrame(ctx, 2); wait();
            IM_CHECK_EQ(workspace.SelectedFrame(), 2u);
            IM_CHECK_EQ(workspace.CurrentCapture()->events[workspace.SelectedEvent()].frame, 2u);
            ClickFrame(ctx, 1); wait();
            if (!android) {
                ReplayDeviceAction(ctx, workspace, gfx::LocalReplayLabel()); wait();
                ReplayDeviceAction(ctx, workspace, "Automatic (based on capture)"); wait();
            }
            ctx->SetRef("//Frames"); IM_CHECK(!ctx->ItemExists("##replay-target"));
            workspace.SelectExecution(0);
            const auto selected = workspace.CurrentCapture()->executions[0].event;
            const auto& selectedEvent = workspace.CurrentCapture()->events[selected];
            ctx->SetRef("//Events");
            ctx->ItemClick(("**/" + std::to_string(selectedEvent.block) + "  " + selectedEvent.name).c_str());
            IM_CHECK_EQ(workspace.SelectedEvent(), selected);
            IM_CHECK_EQ(workspace.SelectedExecution(), 0);
            wait();
            IM_CHECK_EQ(workspace.DisplayedExecution(), 0);
            IM_CHECK(workspace.BaselineImage().Width() > 0);
            IM_CHECK(workspace.ShaderDocumentCount()>=2);IM_CHECK(workspace.Mesh().ScreenVertexCount()>0);
            IM_CHECK(workspace.ExecutionState(0)==gfx::PanelState::Success);
            ImGui::SetWindowFocus("Image");ctx->Yield(3);ctx->SetRef("//Image");
            IM_CHECK(ctx->ItemExists("**/Frame presentation"));IM_CHECK(workspace.SelectedImage().Width()>0);
            if(!android){
                for(const auto* mode:{"Solid coverage","Wireframe","Depth pass & fail","Original"}){
                    ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window); ctx->ComboClick((std::string("##draw-visualization/")+mode).c_str());wait();
                    IM_CHECK(workspace.ExecutionState(0)==gfx::PanelState::Success);
                    IM_CHECK(workspace.SelectedImage().Width()>0);
                    const auto& image=workspace.SelectedImage();const auto center=image.Pixel(image.Width()/2,image.Height()/2);
                    if(std::string(mode)=="Solid coverage"){IM_CHECK_EQ(center[0],255);IM_CHECK(center[1]>100&&center[1]<240);IM_CHECK_EQ(center[2],0);}
                    if(std::string(mode)=="Depth pass & fail"){IM_CHECK_EQ(center[0],0);IM_CHECK_EQ(center[1],255);}
                    ctx->SetRef("//Image");
                }
                IM_CHECK_EQ(workspace.DrawVisualization(),0);
            }else{
                ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window);
                ctx->ComboClick("##draw-visualization/Wireframe");wait();
                if(workspace.DrawVisualization()==0){
                    ctx->SetRef("//Problem");IM_CHECK(ctx->ItemExists("OK"));
                    ReviewScreenshot(ctx,"android-draw-visualization-problem");ctx->ItemClick("OK");
                }else{
                    IM_CHECK(workspace.ExecutionState(0)==gfx::PanelState::Success);
                    workspace.SetDrawVisualization(0);wait();
                }
                IM_CHECK(workspace.SelectedImage().Width()>0);
            }
            ImGui::SetWindowFocus("Pipeline");ctx->Yield(3);ctx->SetRef("//Pipeline");
            ctx->ItemClick("**/VTX");IM_CHECK_EQ(workspace.PipelineStage(),0);
            ctx->ItemClick("**/FS");IM_CHECK_EQ(workspace.PipelineStage(),6);
            IM_CHECK(ctx->ItemExists("**/View shader"));
            if (android) {
                const auto originalWidth = workspace.BaselineImage().Width();
                ReplayDeviceAction(ctx, workspace, gfx::LocalReplayLabel()); wait();
                WaitForInspectionControls(ctx, workspace);
                if (workspace.StateFor("Frames") == gfx::PanelState::Failed) {
                    IM_CHECK(workspace.Status().find("local GPU lacks a Vulkan extension") != std::string::npos);
                    IM_CHECK_EQ(workspace.BaselineImage().Width(), originalWidth);
                    IM_CHECK(workspace.FrameStateFor(1) == gfx::PanelState::Failed);
                    ctx->SetRef("//Problem");ctx->ItemClick("OK");
                } else {
                    IM_CHECK(workspace.StateFor("Frames") == gfx::PanelState::Success);
                    IM_CHECK(workspace.FrameStateFor(1) == gfx::PanelState::Success);
                    IM_CHECK(workspace.BaselineImage().Width() > 0);
                    IM_CHECK(workspace.LastReplayTarget().find(gfx::LocalReplayLabel()) == 0);
                }
                ReplayDeviceAction(ctx, workspace, "Automatic (based on capture)"); wait();
            }
            ctx->SetRef("//Frames"); FrameAction(ctx, "Render frame"); wait();
            IM_CHECK(workspace.Status().find("Replay artifacts:") != std::string::npos);
            IM_CHECK(workspace.LastReplayTarget().find(android ? "Android " : gfx::LocalReplayLabel()) == 0);
            IM_CHECK(workspace.StateFor("Frames") == gfx::PanelState::Success);
            IM_CHECK(workspace.FrameStateFor(1) == gfx::PanelState::Success);
            IM_CHECK(workspace.StateFor("Image") == gfx::PanelState::Success);
            ImGui::SetWindowFocus("Image"); ctx->Yield(2); ctx->SetRef("//Image");
            const auto scale = workspace.BaselineImage().Zoom();
            ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window);
            auto* pixels = ctx->WindowInfo("//Image/image-document/pixels").Window;
            ctx->MouseMoveToPos(ImVec2(pixels->Pos.x + 80, pixels->Pos.y + 80)); ctx->MouseWheelY(2); ctx->Yield(3);
            IM_CHECK(workspace.BaselineImage().Zoom() > scale);
            ctx->SetRef(pixels->ParentWindow);
            ctx->ItemClick("sRGB"); IM_CHECK(!workspace.BaselineImage().SrgbDisplay());
            ctx->SetRef(pixels->ParentWindow);
            ctx->ItemClick("sRGB"); IM_CHECK(workspace.BaselineImage().SrgbDisplay());
            const auto originalPixel=workspace.BaselineImage().Pixel(0,0);
            ctx->ItemClick("##rotate-right");IM_CHECK_EQ(workspace.BaselineImage().Orientation().turns,1u);
            ctx->ItemClick("##rotate-left");IM_CHECK_EQ(workspace.BaselineImage().Orientation().turns,0u);
            ctx->ItemClick("Flip H");IM_CHECK(workspace.BaselineImage().Orientation().horizontal);ctx->ItemClick("Flip H");
            ctx->ItemClick("Flip V");IM_CHECK(workspace.BaselineImage().Orientation().vertical);ctx->ItemClick("Flip V");
            IM_CHECK(workspace.BaselineImage().Pixel(0,0)==originalPixel);
            IM_CHECK(std::abs(ctx->ItemInfo("Fit").RectFull.GetCenter().y - ctx->ItemInfo("##scale").RectFull.GetCenter().y) < 3);
            IM_CHECK(ctx->ItemInfo("##scale").RectFull.GetWidth()<=ImGui::GetFontSize()*14+1);
            IM_CHECK(ctx->ItemInfo("##range-bar").RectFull.GetWidth()<=ImGui::GetFontSize()*14+1);
            const auto baselinePixel = workspace.BaselineImage().Pixel(workspace.BaselineImage().Width() / 2, workspace.BaselineImage().Height() / 2);
            FrameAction(ctx, "Dump selected resources"); wait();
            IM_CHECK(workspace.Status().find("Replay artifacts:") != std::string::npos);
            IM_CHECK(!workspace.Resources().empty());
            IM_CHECK_EQ(workspace.Mesh().ScreenVertexCount(),3);
            IM_CHECK(std::abs(workspace.Mesh().ScreenVertex(0)[0])<.00001f);
            IM_CHECK(std::abs(workspace.Mesh().ScreenVertex(0)[1]+.5f)<.00001f);
            IM_CHECK(std::abs(workspace.Mesh().ScreenVertex(0)[3]-1)<.00001f);
            const auto imageResource = std::find_if(workspace.Resources().begin(), workspace.Resources().end(), [](const auto& artifact) { return artifact.file.extension() == ".bmp"; });
            IM_CHECK(imageResource != workspace.Resources().end());
            ImGui::SetWindowFocus("Resources"); ctx->Yield(2);
            ctx->SetRef("//Resources"); ctx->ItemClick("resource-tabs/Replay data");
            ctx->ItemClick(("**/" + imageResource->file.filename().u8string()).c_str()); wait();
            IM_CHECK(workspace.Status().find("Replay resource:") != std::string::npos);
            ctx->SetRef("//Image"); ctx->ItemClick("**/Frame presentation");
            const auto& event = workspace.CurrentCapture()->events[workspace.SelectedEvent()];
            const auto& stages = workspace.CurrentCapture()->pipelines.at(event.pipeline);
            auto fragment = std::find_if(stages.begin(), stages.end(), [](const auto& stage) {
                return stage.stage.find("FRAGMENT") != std::string::npos;
            });
            IM_CHECK(fragment != stages.end());
            ImGui::SetWindowFocus("Pipeline");ctx->Yield(3);ctx->SetRef("//Pipeline");
            ctx->ItemClick("**/FS");ctx->ItemClick("**/View shader");wait();
            IM_CHECK(workspace.Editor().GetText().find("#version") != std::string::npos);
            IM_CHECK(!ImGui::FindWindowByName("Shader")->Hidden);
            auto* code = EditorWindow(); IM_CHECK(code != nullptr);
            IM_CHECK(code->Size.x > ImGui::FindWindowByName("Shader")->InnerRect.GetWidth() - 40);
            ImGuiWindow* references = nullptr;
            for (auto* candidate : GImGui->Windows) if (candidate->Active && std::string(candidate->Name).rfind("Shader/pipeline-uses_",0)==0) references=candidate;
            IM_CHECK(references!=nullptr); IM_CHECK(references->Pos.y>=code->Pos.y+code->Size.y-2);
            const auto beforeJump = workspace.Editor().GetText();
            ctx->SetRef("//Shader"); ctx->ItemClick(("**/" + std::to_string(event.pipeline)).c_str()); ctx->Yield(2);
            IM_CHECK_EQ(workspace.Editor().GetText(), beforeJump);
            IM_CHECK_EQ(workspace.InspectedPipeline(), event.pipeline);
            ImGui::SetWindowFocus("Shader"); ctx->Yield(2);
            ctx->SetRef("//Shader");
            wait();
            IM_CHECK(workspace.Editor().GetText().find("#version")!=std::string::npos);
            IM_CHECK(ComboDiscovered(ctx, "##representation", "SPIR-V assembly"));
            IM_CHECK(workspace.Editor().GetText().find("OpEntryPoint") != std::string::npos);
            IM_CHECK(ComboDiscovered(ctx, "##representation", "Debug metadata"));
            IM_CHECK(workspace.Editor().GetText().find("binary_sha256") != std::string::npos);
            IM_CHECK(workspace.Editor().IsReadOnly());
            IM_CHECK(ComboDiscovered(ctx, "##representation", "Reconstructed GLSL"));
            IM_CHECK(workspace.Editor().GetText().find("#version") != std::string::npos);
            ctx->SetRef("//Shader"); ctx->ItemClick("Edit");
            auto* window = EditorWindow();
            IM_CHECK(window != nullptr);
            ctx->MouseMoveToPos(ImVec2(window->Pos.x + 120, window->Pos.y + 50));
            ctx->MouseClick(ImGuiMouseButton_Left);
            ctx->KeyPress(kShortcutModifier | ImGuiKey_A);
            const char* lines[] = {"#version 450", "layout(location=0) in vec3 fragColor;", "layout(location=0) out vec4 outColor;",
                "void main(){outColor=vec4(1.0,0.0,1.0,1.0)+vec4(fragColor*0.0,0.0);}"};
            for (auto line : lines) { ctx->KeyChars(line); ctx->KeyPress(ImGuiKey_Enter); }
            ctx->SetRef("//Shader"); ctx->ItemClick("Compile"); wait();
            IM_CHECK(workspace.Status().find("Candidate compiled and validated:") != std::string::npos);
            ctx->ItemClick("Apply"); wait();
            IM_CHECK(workspace.Status().find("Baseline/modified replay complete") != std::string::npos);
            const auto& image = workspace.ModifiedImage();
            IM_CHECK(image.Width() > 0 && image.Height() > 0);
            const auto pixel = image.Pixel(image.Width() / 2, image.Height() / 2);
            IM_CHECK_EQ(pixel[0], 255); IM_CHECK_EQ(pixel[1], 0); IM_CHECK_EQ(pixel[2], 255);
            if (const char* screenshot = std::getenv("GFXRECON_GUI_SCREENSHOT")) {
                ShaderAction(ctx, "Top");
                ctx->Yield(3);
                const auto* viewport = ImGui::GetMainViewport();
                ctx->CaptureReset();
                ctx->CaptureArgs->InCaptureRect = ImRect(viewport->Pos,
                    ImVec2(viewport->Pos.x + viewport->Size.x, viewport->Pos.y + viewport->Size.y));
                std::snprintf(ctx->CaptureArgs->InOutputFile, sizeof(ctx->CaptureArgs->InOutputFile), "%s", screenshot);
                IM_CHECK(ctx->CaptureScreenshot());
                IM_CHECK(std::filesystem::is_regular_file(std::filesystem::u8path(screenshot)));
            }
            ctx->SetRef("//Frames"); FrameAction(ctx, "Render frame"); wait();
            IM_CHECK(workspace.BaselineImage().Pixel(workspace.BaselineImage().Width() / 2, workspace.BaselineImage().Height() / 2) == pixel);
            // A compile failure must leave the last working override and image intact.
            ImGui::SetWindowFocus("Shader"); ctx->Yield(2);
            window = EditorWindow();
            ctx->MouseMoveToPos(ImVec2(window->Pos.x + 120, window->Pos.y + 50)); ctx->MouseClick(ImGuiMouseButton_Left);
            ctx->KeyPress(kShortcutModifier | ImGuiKey_A); ctx->KeyChars("#version 450\nvoid main( syntax error");
            ctx->SetRef("//Shader"); ctx->ItemClick("Compile"); wait();
            IM_CHECK(workspace.Status().find("ERROR") != std::string::npos);
            IM_CHECK(workspace.StateFor("Shader") == gfx::PanelState::Failed);
            ctx->SetRef("//Problem");ctx->ItemClick("OK");ctx->SetRef("//Shader");
            IM_CHECK((ctx->ItemInfo("Apply").ItemFlags & ImGuiItemFlags_Disabled) != 0);
            IM_CHECK(workspace.BaselineImage().Pixel(workspace.BaselineImage().Width() / 2, workspace.BaselineImage().Height() / 2) == pixel);
            // Change selection before yielding to Poll: a warm cache hit can
            // finish during the UI helper's mouse-click frames.
            workspace.StartFrameReplayForTests(); IM_CHECK(workspace.Busy());
            workspace.SelectExecution(workspace.CurrentCapture()->executions.size() - 1); wait();
            IM_CHECK(workspace.Status().find("previous selection") != std::string::npos);
            IM_CHECK(workspace.BaselineImage().Pixel(workspace.BaselineImage().Width() / 2, workspace.BaselineImage().Height() / 2) == pixel);
            workspace.SelectExecution(0);
            ImGui::SetWindowFocus("Shader");ctx->Yield(3);ctx->SetRef("//Shader");
#ifdef _WIN32
            {
                const auto authored=workspace.Editor().GetText();
                _putenv_s("GFXRECON_GUI_TEST_RESET_FAILURE","1");
                struct ClearResetFailure{~ClearResetFailure(){_putenv_s("GFXRECON_GUI_TEST_RESET_FAILURE","");}} clearResetFailure;
                ctx->ItemClick("Reset shader");wait();IM_CHECK(workspace.Status().find("Simulated reset replay failure")!=std::string::npos);
                IM_CHECK_EQ(workspace.Editor().GetText(),authored);IM_CHECK(workspace.HasUnsavedEdits());
                IM_CHECK(workspace.BaselineImage().Pixel(workspace.BaselineImage().Width()/2,workspace.BaselineImage().Height()/2)==pixel);
                ctx->SetRef("//Problem");ctx->ItemClick("OK");ctx->SetRef("//Shader");
            }
#endif
            ImGui::SetWindowFocus("Shader");ctx->Yield(3);ctx->SetRef("//Shader");ctx->ItemClick("Reset shader");wait();
            IM_CHECK(workspace.Status().find("Shader reset to captured original and replayed") != std::string::npos);
            IM_CHECK(workspace.BaselineImage().Pixel(workspace.BaselineImage().Width() / 2, workspace.BaselineImage().Height() / 2) == baselinePixel);
            IM_CHECK(!workspace.HasUnsavedEdits());IM_CHECK(workspace.Editor().IsReadOnly());IM_CHECK(!workspace.Editor().CanUndo());IM_CHECK(!workspace.Editor().CanRedo());IM_CHECK_EQ(workspace.ModifiedImage().Width(),0);
            ImGui::SetWindowFocus("Shader");ctx->Yield(3);ctx->SetRef("//Shader");
            IM_CHECK((ctx->ItemInfo("Undo").ItemFlags&ImGuiItemFlags_Disabled)!=0);IM_CHECK((ctx->ItemInfo("Redo").ItemFlags&ImGuiItemFlags_Disabled)!=0);IM_CHECK((ctx->ItemInfo("Apply").ItemFlags&ImGuiItemFlags_Disabled)!=0);
            ReviewScreenshot(ctx,"shader-reset");
        };
        if (desktopFixture && androidFixture) {
            auto* androidTest = IM_REGISTER_TEST(engine, "integration", "Android capture automatic target render dump edit and revert");
            androidTest->UserData = app; androidTest->ArgVariant = 1; androidTest->TestFunc = t->TestFunc;
        }
        if (captureDeviceFixture && (desktopFixture || androidFixture)) {
            auto* captureTest = IM_REGISTER_TEST(engine, "integration", "Android GUI capture inspect render dump edit and revert");
            captureTest->UserData = app; captureTest->ArgVariant = 2; captureTest->TestFunc = t->TestFunc;
        }
        if (windowsCaptureFixture && (desktopFixture || androidFixture || captureDeviceFixture)) {
            auto* captureTest = IM_REGISTER_TEST(engine, "integration", "Windows GUI capture inspect render dump edit and revert");
            captureTest->UserData = app; captureTest->ArgVariant = 3; captureTest->TestFunc = t->TestFunc;
        }
    }

    if(std::getenv("GFXRECON_GUI_MESH_CAPTURE")) {
        t=IM_REGISTER_TEST(engine,"integration","indexed input geometry and post-VS uniform replay preview");t->UserData=app;
        t->TestFunc=[](ImGuiTestContext* ctx){
            auto& workspace=static_cast<App*>(ctx->Test->UserData)->Workspace();
            workspace.SetReplayMode(gfx::ReplayMode::Local);workspace.SetValidationReplayForTests(false);workspace.Open(std::getenv("GFXRECON_GUI_MESH_CAPTURE"));WaitForWorkspace(ctx,workspace);
            IM_CHECK(workspace.CurrentCapture()!=nullptr);workspace.SelectExecution(0);
            WaitForInspectionControls(ctx, workspace);
            ImGui::SetWindowFocus("Pipeline");ctx->Yield(3);ctx->SetRef("//Pipeline");ctx->ItemClick("**/VTX");ctx->ItemClick("**/Mesh");WaitForWorkspace(ctx,workspace);
            IM_CHECK_EQ(workspace.Mesh().InputVertexCount(),36);
            IM_CHECK_EQ(workspace.Mesh().ScreenVertexCount(),36);
            const auto clip=workspace.Mesh().ScreenVertex(0);
            IM_CHECK(std::abs(clip[0]+.65f)<.00001f);IM_CHECK(std::abs(clip[1]+.6f)<.00001f);
            IM_CHECK(std::abs(clip[2]-.3f)<.00001f);IM_CHECK(std::abs(clip[3]-.75f)<.00001f);
            ImGui::SetWindowFocus("Mesh");ctx->Yield(3);ctx->SetRef("//Mesh");
            ctx->ItemClick("mesh-views/Preview");ctx->Yield(2);
            IM_CHECK(workspace.Mesh().PreviewCenter()[2]>40);
            const auto fitted=workspace.Mesh().PreviewCenter();auto* meshWindow=ImGui::FindWindowByName("Mesh");const auto center=meshWindow->InnerRect.GetCenter();
            ctx->MouseMoveToPos(center);ctx->MouseDown(ImGuiMouseButton_Left);ctx->MouseMoveToPos(ImVec2(center.x+50,center.y+20));ctx->MouseUp(ImGuiMouseButton_Left);ctx->Yield(3);
            IM_CHECK(workspace.Mesh().PreviewCenter()!=fitted);ctx->ItemClick("Fit");ctx->Yield(3);IM_CHECK(workspace.Mesh().PreviewCenter()==fitted);
            ctx->ComboClick("##mesh-mode/Wireframe");ctx->ComboClick("##mesh-space/Screen (post-VS)");ctx->Yield(3);
            ctx->ComboClick("##mesh-space/Local (input)");ctx->ComboClick("##mesh-mode/Solid");
            if(const auto screenshot=std::getenv("GFXRECON_GUI_MESH_SCREENSHOT")){
                ctx->Yield(3);const auto* viewport=ImGui::GetMainViewport();ctx->CaptureReset();
                ctx->CaptureArgs->InCaptureRect=ImRect(viewport->Pos,ImVec2(viewport->Pos.x+viewport->Size.x,viewport->Pos.y+viewport->Size.y));
                std::snprintf(ctx->CaptureArgs->InOutputFile,sizeof(ctx->CaptureArgs->InOutputFile),"%s",screenshot);IM_CHECK(ctx->CaptureScreenshot());
                ctx->ComboClick("##mesh-space/Screen (post-VS)");ctx->ComboClick("##mesh-mode/Wireframe");ctx->Yield(3);
                const auto base=std::filesystem::u8path(screenshot);const auto wire=base.parent_path()/(base.stem().u8string()+"-wire.png");
                std::snprintf(ctx->CaptureArgs->InOutputFile,sizeof(ctx->CaptureArgs->InOutputFile),"%s",wire.u8string().c_str());IM_CHECK(ctx->CaptureScreenshot());
            }
        };
    }

    if(desktopFixture){
        t=IM_REGISTER_TEST(engine,"integration","Light draw replay fetches missing views and Full preloads supported views");t->UserData=app;
        t->TestFunc=[](ImGuiTestContext* ctx){
            auto& w=static_cast<App*>(ctx->Test->UserData)->Workspace();WaitForWorkspace(ctx,w);
            const bool originalPolicy=w.FullDrawReplay();
            struct Restore{gfx::Workspace& w;bool full;~Restore(){w.SetFullDrawReplay(full);}} restore{w,originalPolicy};
            w.SetFullDrawReplay(false);w.SetReplayMode(gfx::ReplayMode::Local);
            w.Open(std::getenv("GFXRECON_GUI_TEST_CAPTURE"));WaitForWorkspace(ctx,w);
            const auto settings=std::filesystem::u8path(ExeDirectory())/"test-state";
            auto readPreference=[&](){std::ifstream file(settings/"gfxrecon_preferences.json");return gfx::Json::parse(file).at("full_draw_replay").get<bool>();};
            auto replayCount=[&](){size_t n=0;for(const auto& f:std::filesystem::recursive_directory_iterator(settings/"sessions"))if(f.is_regular_file()&&f.path().filename()=="manifest.json"){
                std::ifstream in(f.path());const auto j=gfx::Json::parse(in);
                bool coverage=false;const auto config=f.path().parent_path()/"gui-visualization.json";
                if(std::filesystem::is_regular_file(config)){std::ifstream input(config);coverage=gfx::Json::parse(input).value("coverage_variant",false);}
                if(j.value("complete",false)&&!j.value("dump_request",gfx::Json{}).is_null()&&!coverage)++n;
            }return n;};
            IM_CHECK(!readPreference());const auto before=replayCount();
            w.SelectExecution(0,true);WaitForWorkspace(ctx,w);
            IM_CHECK(w.ExecutionState(0)==gfx::PanelState::Success);IM_CHECK_EQ(w.CachedDrawModeCount(),1u);IM_CHECK_EQ(replayCount(),before+1);
            w.SetDrawVisualization(2);
            for(int i=0;i<300&&!w.Busy();++i){ctx->Yield();std::this_thread::sleep_for(std::chrono::milliseconds(5));}
            IM_CHECK(w.Busy());w.SetDrawVisualization(5);WaitForWorkspace(ctx,w);
            IM_CHECK_EQ(w.DrawVisualization(),5);IM_CHECK_EQ(w.CachedDrawModeCount(),4u);IM_CHECK_EQ(replayCount(),before+4);
            w.SetDrawVisualization(0);IM_CHECK(!w.Busy()&&!w.HasPendingWork());
            w.SetDrawVisualization(5);IM_CHECK(!w.Busy()&&!w.HasPendingWork());IM_CHECK_EQ(replayCount(),before+4);
            ctx->MenuClick("//##MainMenuBar/File/Settings...");ctx->SetRef("//Settings");SettingsCombo(ctx,"Draw replay/Full (all views)");
            IM_CHECK(w.FullDrawReplay());IM_CHECK(readPreference());ctx->ItemClick("Close");
            w.SelectExecution(0,true);WaitForWorkspace(ctx,w);
            IM_CHECK(w.CachedDrawModeCount()>=5u);IM_CHECK_EQ(replayCount(),before+9);
            ctx->MenuClick("//##MainMenuBar/File/Settings...");ctx->SetRef("//Settings");SettingsCombo(ctx,"Draw replay/Light (on demand)");
            IM_CHECK(!w.FullDrawReplay());IM_CHECK(!readPreference());ctx->ItemClick("Close");
        };
    }
    if(std::getenv("GFXRECON_GUI_CAPTURE_MIP_CAPTURE")){
        t=IM_REGISTER_TEST(engine,"integration","Mali game texture mip selection reads compressed subresources");t->UserData=app;
        t->TestFunc=[](ImGuiTestContext* ctx){
            auto& w=static_cast<App*>(ctx->Test->UserData)->Workspace();
            w.SetCaptureUiFixture({}, {},std::getenv("GFXRECON_GUI_CAPTURE_MIP_SERIAL"));
            struct Restore{gfx::Workspace& w;~Restore(){w.ClearCaptureUiFixture();}} restore{w};
            w.SetReplayMode(gfx::ReplayMode::Android);w.SetMemoryTranslation("remap");w.SetFullDrawReplay(false);
            w.Open(std::getenv("GFXRECON_GUI_CAPTURE_MIP_CAPTURE"));WaitForWorkspace(ctx,w);
            const auto execution=std::getenv("GFXRECON_GUI_CAPTURE_MIP_EXECUTION")?std::atoi(std::getenv("GFXRECON_GUI_CAPTURE_MIP_EXECUTION")):18;
            w.SelectExecution(execution,true);WaitForWorkspace(ctx,w);IM_CHECK(w.ExecutionState(execution)==gfx::PanelState::Success);
            gfx::ResourceArtifact input;for(const auto& asset:w.Resources())if(asset.metadata.value("category","")=="input"&&asset.metadata.value("mipLevels",0u)>1){input=asset;break;}
            IM_CHECK(!input.file.empty());ctx->LogInfo("Texture %llu has %u mip levels",input.metadata.value("imageId",uint64_t(0)),input.metadata.value("mipLevels",0u));
            w.OpenImageForTests(input);WaitForWorkspace(ctx,w);const int width=w.SelectedImage().Width(),height=w.SelectedImage().Height();IM_CHECK(width>0&&height>0);
            const auto mip=std::min(2u,input.metadata.value("mipLevels",1u)-1);ctx->WindowFocus("//Image");ctx->Yield(3);
            ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window);ctx->ComboClick(("##image-mip/Mip "+std::to_string(mip)).c_str());WaitForWorkspace(ctx,w);
            IM_CHECK_EQ(w.ImageMetadataForTests().value("mipLevel",0u),mip);IM_CHECK_EQ(w.SelectedImage().Width(),std::max(1,width>>mip));IM_CHECK_EQ(w.SelectedImage().Height(),std::max(1,height>>mip));
            ReviewScreenshot(ctx,"mali-game-input-mip");
            ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window);ctx->ComboClick("##image-mip/Mip 0");IM_CHECK(!w.Busy());IM_CHECK_EQ(w.SelectedImage().Width(),width);
            if(std::getenv("GFXRECON_GUI_CAPTURE_SCALAR_OVERLAY")){
                gfx::ResourceArtifact depth;for(const auto& asset:w.Resources())if(asset.metadata.value("category","")=="output"&&asset.metadata.value("aspect","")=="DEPTH"){depth=asset;break;}
                IM_CHECK(!depth.file.empty());w.OpenImageForTests(depth);ctx->Yield(3);
                ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window);ctx->ComboClick("##draw-visualization/Orange outline");WaitForWorkspace(ctx,w);
                IM_CHECK_EQ(w.ImageMetadataForTests().value("aspect",std::string{}),"DEPTH");IM_CHECK(w.SelectedImage().HasOverlay()&&w.SelectedImage().HasDepthValues());
                const auto annotation=gfx::LoadImage(std::filesystem::u8path(w.ImageMetadataForTests().at("overlayFile").get<std::string>()));
                size_t covered=0;for(size_t p=3;p<annotation.rgba.size();p+=4)covered+=annotation.rgba[p]!=0;
                ctx->LogInfo("Mali outline pixels: %zu",covered);IM_CHECK(covered>0);
                ReviewScreenshot(ctx,"mali-game-depth-outline");
            }
        };
    }
    if(std::getenv("GFXRECON_GUI_SUBRESOURCE_CAPTURE")){
        t=IM_REGISTER_TEST(engine,"integration","mip preview reads levels on demand and scalar diagnostics preserve values");t->UserData=app;
        t->TestFunc=[](ImGuiTestContext* ctx){
            auto& w=static_cast<App*>(ctx->Test->UserData)->Workspace();w.SetReplayMode(gfx::ReplayMode::Local);w.SetFullDrawReplay(false);w.SetValidationReplayForTests(false);
            w.Open(std::getenv("GFXRECON_GUI_SUBRESOURCE_CAPTURE"));WaitForWorkspace(ctx,w);w.SelectExecution(0,true);WaitForInspectionControls(ctx,w);
            ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window);IM_CHECK(ctx->ItemExists("##image-mip"));
            const auto selectorWidth=ctx->ItemInfo("##image-mip").RectFull.GetWidth();
            IM_CHECK_EQ(ctx->ItemInfo("##draw-visualization").RectFull.GetWidth(),selectorWidth);
            IM_CHECK_EQ(ctx->ItemInfo("##indirect-subdraw").RectFull.GetWidth(),selectorWidth);
            IM_CHECK((ctx->ItemInfo("##image-mip").ItemFlags&ImGuiItemFlags_Disabled)!=0);
            ctx->ItemClick("image-documents/Frame presentation");ctx->Yield(3);IM_CHECK(ctx->ItemExists("##image-mip"));
            IM_CHECK((ctx->ItemInfo("##image-mip").ItemFlags&ImGuiItemFlags_Disabled)!=0);
            auto find=[&](const char* category,const char* aspect){for(const auto& asset:w.Resources())if(asset.metadata.value("category","")==category&&asset.metadata.value("aspect","")==aspect)return asset;return gfx::ResourceArtifact{};};
            const auto input=find("input","COLOR");IM_CHECK(!input.file.empty());IM_CHECK_EQ(input.metadata.at("mipLevels").get<int>(),4);
            w.OpenImageForTests(input);ctx->Yield(3);const auto tabs=w.ImageDocumentCountForTests();IM_CHECK_EQ(w.SelectedImage().Width(),8);IM_CHECK_EQ(w.SelectedImage().Pixel(0,0)[0],255);
            IM_CHECK((ctx->ItemInfo("##image-mip").ItemFlags&ImGuiItemFlags_Disabled)==0);
            for(const auto mip:{3,1}){
                ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window);ctx->ComboClick(("##image-mip/Mip "+std::to_string(mip)).c_str());WaitForWorkspace(ctx,w);
                IM_CHECK_EQ(w.ImageMetadataForTests().at("mipLevel").get<int>(),mip);IM_CHECK_EQ(w.SelectedImage().Width(),8>>mip);IM_CHECK_EQ(w.ImageDocumentCountForTests(),tabs);
                IM_CHECK_EQ(w.SelectedImage().Pixel(0,0)[1],255);if(mip==1)IM_CHECK_EQ(w.SelectedImage().Pixel(0,0)[0],0);
            }
            ReviewScreenshot(ctx,"input-mip-1");
            ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window);ctx->ComboClick("##image-mip/Mip 3");IM_CHECK(!w.Busy()&&!w.HasPendingWork());
            const auto depth=find("output","DEPTH"),stencil=find("output","STENCIL");IM_CHECK(!depth.file.empty()&&!stencil.file.empty());
            const auto depthHash=gfx::Sha256File(depth.file),stencilHash=gfx::Sha256File(stencil.file);
            w.OpenImageForTests(depth);ctx->Yield(3);const auto depthPixel=w.SelectedImage().Pixel(w.SelectedImage().Width()/2,w.SelectedImage().Height()/2);
            for(const auto* mode:{"Solid coverage","Wireframe","Depth pass & fail","UV density","Orange outline"}){
                ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window);ctx->ComboClick((std::string("##draw-visualization/")+mode).c_str());WaitForWorkspace(ctx,w);
                IM_CHECK_EQ(w.ImageMetadataForTests().value("aspect",std::string{}),"DEPTH");IM_CHECK(w.SelectedImage().HasOverlay()&&w.SelectedImage().HasDepthValues());
                IM_CHECK(w.SelectedImage().Pixel(w.SelectedImage().Width()/2,w.SelectedImage().Height()/2)==depthPixel);
                IM_CHECK(gfx::Sha256File(depth.file)==depthHash);ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window);ctx->ItemClick("Auto");IM_CHECK(w.SelectedImage().HasOverlay());
            }
            ReviewScreenshot(ctx,"depth-orange-outline");
            const auto stencilWithOverlay=find("output","STENCIL");IM_CHECK(stencilWithOverlay.metadata.contains("overlayFile"));
            w.OpenImageForTests(stencilWithOverlay);ctx->Yield(3);IM_CHECK(w.SelectedImage().HasOverlay());
            IM_CHECK(gfx::Sha256File(stencil.file)==stencilHash);w.SetDrawVisualization(1);ctx->Yield(3);IM_CHECK(!w.Busy());IM_CHECK_EQ(w.ImageMetadataForTests().value("aspect",std::string{}),"STENCIL");IM_CHECK(w.SelectedImage().HasOverlay());
            ReviewScreenshot(ctx,"stencil-solid-coverage");w.SetDrawVisualization(0);ctx->Yield(3);IM_CHECK(!w.SelectedImage().HasOverlay());
        };
    }
    if(const auto indirect=std::getenv("GFXRECON_GUI_INDIRECT_CAPTURE")) {
        t=IM_REGISTER_TEST(engine,"integration","native indirect batch visualization and latest subdraw selection");t->UserData=app;
        t->TestFunc=[](ImGuiTestContext* ctx){
            auto& w=static_cast<App*>(ctx->Test->UserData)->Workspace();
            w.SetReplayMode(gfx::ReplayMode::Local);w.SetValidationReplayForTests(false);w.Open(std::getenv("GFXRECON_GUI_INDIRECT_CAPTURE"));WaitForWorkspace(ctx,w);
            w.SelectExecution(0,true);WaitForInspectionControls(ctx,w);ctx->WindowFocus("//Image");ctx->Yield(3);
            ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window);
            IM_CHECK(ctx->ItemExists("##indirect-subdraw"));
            auto orange=[&](){const auto& image=w.SelectedImage();size_t count=0;for(int y=0;y<image.Height();++y)for(int x=0;x<image.Width();++x){const auto p=image.Pixel(x,y);if(p[0]>250&&p[1]>120&&p[1]<240&&p[2]<5)++count;}return count;};
            ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window);ctx->ComboClick("##draw-visualization/Solid coverage");WaitForWorkspace(ctx,w);IM_CHECK(w.ExecutionState(0)==gfx::PanelState::Success);
            const auto all=orange();IM_CHECK(all>10000);size_t sum=0;
            for(int i=0;i<3;++i){ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window);ctx->ComboClick(("##indirect-subdraw/###subdraw-"+std::to_string(i)).c_str());WaitForWorkspace(ctx,w);
                IM_CHECK_EQ(w.SelectedSubdraw(),i);IM_CHECK(w.ExecutionState(0)==gfx::PanelState::Success);const auto count=orange();IM_CHECK(count>10000);IM_CHECK(count<all);sum+=count;}
            IM_CHECK_EQ(sum,all);
            w.SetDrawVisualization(1,0);w.SetDrawVisualization(2,1);w.SetDrawVisualization(1,2);WaitForWorkspace(ctx,w);
            IM_CHECK_EQ(w.SelectedSubdraw(),2);IM_CHECK_EQ(w.DrawVisualization(),1);IM_CHECK(w.ExecutionState(0)==gfx::PanelState::Success);IM_CHECK(orange()<all);
            ReviewScreenshot(ctx,"indirect-draw-visualization");
            ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window);ctx->ComboClick("##indirect-subdraw/All 3 draws");WaitForWorkspace(ctx,w);IM_CHECK_EQ(orange(),all);
            ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window);ctx->ComboClick("##draw-visualization/Original");WaitForWorkspace(ctx,w);IM_CHECK_EQ(orange(),0u);
            ctx->SetRef(ctx->WindowInfo("//Image/image-document").Window);ctx->ComboClick("##draw-visualization/Orange outline");WaitForWorkspace(ctx,w);IM_CHECK(orange()>0);IM_CHECK(orange()<all/5);IM_CHECK(!w.Busy());ReviewScreenshot(ctx,"orange-outline");
        };
    }

    if (desktopFixture) {
        t=IM_REGISTER_TEST(engine,"integration","completed draw inspections restore locally and preserve geometry");t->UserData=app;
        t->TestFunc=[](ImGuiTestContext* ctx){
            auto& w=static_cast<App*>(ctx->Test->UserData)->Workspace();
            const bool full=w.FullDrawReplay();
            struct Restore{gfx::Workspace& w;bool full;~Restore(){w.SetFullDrawReplay(full);}} restore{w,full};
            w.SetFullDrawReplay(false);w.SetReplayMode(gfx::ReplayMode::Local);
            w.Open(std::getenv("GFXRECON_GUI_TEST_CAPTURE"));WaitForWorkspace(ctx,w);
            w.SelectExecution(0,true);WaitForWorkspace(ctx,w);IM_CHECK(w.ExecutionState(0)==gfx::PanelState::Success);
            const auto vertices=w.Mesh().InputVertexCount();
            w.SetDrawVisualization(1);WaitForWorkspace(ctx,w);IM_CHECK(w.CachedDrawModeCount()>=2u);
            w.SetDrawVisualization(0);w.SelectExecution(1,true);WaitForWorkspace(ctx,w);
            w.SelectExecution(0,true);WaitForWorkspace(ctx,w);
            IM_CHECK(w.Status().find("Restored draw 0 from memory")!=std::string::npos);
            IM_CHECK_EQ(w.DisplayedExecution(),0);IM_CHECK_EQ(w.Mesh().InputVertexCount(),vertices);
            IM_CHECK(w.CachedDrawModeCount()>=2u);
            w.SelectExecution(0,true);IM_CHECK(!w.Busy()&&!w.HasPendingWork());
            w.SetDrawVisualization(1);IM_CHECK(!w.Busy()&&!w.HasPendingWork());
            w.StartFrameReplayForTests();WaitForWorkspace(ctx,w);IM_CHECK_EQ(w.DisplayedExecution(),-1);
            w.SelectExecution(0,true);WaitForWorkspace(ctx,w);IM_CHECK_EQ(w.DisplayedExecution(),0);
            IM_CHECK(w.Status().find("Restored draw 0 from memory")!=std::string::npos);
            w.SetDrawVisualization(0);w.Open(std::getenv("GFXRECON_GUI_TEST_CAPTURE"));WaitForWorkspace(ctx,w);
            w.SelectExecution(0,true);WaitForWorkspace(ctx,w);
            IM_CHECK(w.Status().find("Restored draw")==std::string::npos);
        };
        t=IM_REGISTER_TEST(engine,"integration","latest draw wins and shader preempts slow preview");t->UserData=app;
        t->TestFunc=[](ImGuiTestContext* ctx){
            auto& w=static_cast<App*>(ctx->Test->UserData)->Workspace();
            w.Open(std::getenv("GFXRECON_GUI_TEST_CAPTURE"));WaitForWorkspace(ctx,w);
            IM_CHECK(w.CurrentCapture()->executions.size()>=3);
            ImGui::SetWindowFocus("Image");ctx->Yield(3);
            w.SelectExecution(0,true);w.SelectExecution(1,true);w.SelectExecution(2,true);
            IM_CHECK_EQ(w.SelectedExecution(),2);WaitForWorkspace(ctx,w);
            IM_CHECK_EQ(w.DisplayedExecution(),2);IM_CHECK(w.BaselineImage().Width()>0);
            ctx->Yield(30);IM_CHECK(!w.Busy());IM_CHECK(!w.HasPendingWork());
#ifdef _WIN32
            const auto replay=w.ConfiguredTools().at("replay");
            struct RestoreReplay {gfx::Workspace& w;std::string path;~RestoreReplay(){w.ConfigureReplayFixture(path);}} restoreReplay{w,replay};
            const auto helper=std::filesystem::u8path(gfx::NativeArguments()[0]).parent_path()/"gfxrecon_core_tests.exe";
            IM_CHECK(std::filesystem::is_regular_file(helper));
            _putenv_s("GFXRECON_GUI_TEST_SLOW_REPLAY","1");
            struct RestoreEnvironment {~RestoreEnvironment(){_putenv_s("GFXRECON_GUI_TEST_SLOW_REPLAY","");}} restore;
            w.RequestTools();ctx->Yield(2);ctx->SetRef("//Settings");ctx->ItemOpen(SettingsItem(ctx,"Tool configuration"));
            ctx->ItemInputValue(SettingsItem(ctx,"replay"),helper.u8string().c_str());ctx->ItemClick("Close");
            w.SetReplayMode(gfx::ReplayMode::Local);w.SelectFrame(1);ctx->Yield(3);IM_CHECK(w.Busy());
            const auto started=std::chrono::steady_clock::now();
            w.LoadShader(w.CurrentCapture()->pipelines.begin()->second.front());
            WaitForWorkspace(ctx,w);
            IM_CHECK(std::chrono::duration<double>(std::chrono::steady_clock::now()-started).count()<4);
            IM_CHECK(!w.Editor().GetText().empty());
            w.RequestTools();ctx->Yield(2);ctx->SetRef("//Settings");ctx->ItemOpen(SettingsItem(ctx,"Tool configuration"));
            ctx->ItemInputValue(SettingsItem(ctx,"replay"),replay.c_str());ctx->ItemClick("Close");
            w.ConfigureReplayFixture(helper.u8string());w.SelectExecution(0,true);
            for(int i=0;i<300&&!w.Busy();++i){ctx->Yield();std::this_thread::sleep_for(std::chrono::milliseconds(5));}
            IM_CHECK(w.Busy());
            ImGui::SetWindowFocus("Pipeline");ctx->Yield(4);
            IM_CHECK(w.Refreshing("Pipeline")&&w.Refreshing("Image")&&w.Refreshing("Shader")&&w.Refreshing("Mesh")&&w.Refreshing("Resources"));
            IM_CHECK(!w.Refreshing("Events")&&!w.Refreshing("Console")&&!w.Refreshing("Frames"));
            ctx->SetRef("//Pipeline");IM_CHECK(ctx->ItemExists("**/##block-input"));
            const int stageBefore=w.PipelineStage();ctx->MouseMoveToPos(ctx->ItemInfo("**/VS").RectFull.GetCenter());ctx->MouseClick();IM_CHECK_EQ(w.PipelineStage(),stageBefore);
            ReviewScreenshot(ctx,"refresh-overlay");
            w.SelectExecution(1,true);w.SelectExecution(2,true);
            IM_CHECK(w.ExecutionState(0)==gfx::PanelState::Inactive);IM_CHECK_EQ(w.SelectedExecution(),2);
            w.ConfigureReplayFixture(replay);IM_CHECK(w.ConfiguredTools().at("replay")==replay);
            const auto supersededAt=std::chrono::steady_clock::now();w.SelectExecution(2,true);WaitForWorkspace(ctx,w);
            IM_CHECK(std::chrono::duration<double>(std::chrono::steady_clock::now()-supersededAt).count()<6);
            IM_CHECK(w.ExecutionState(2)==gfx::PanelState::Success);IM_CHECK_EQ(w.DisplayedExecution(),2);
            IM_CHECK(!w.Refreshing("Pipeline")&&!w.Refreshing("Image"));
            w.ConfigureReplayFixture((std::filesystem::temp_directory_path()/"gfxrecon-missing-backend.exe").u8string());w.SelectExecution(2,true);WaitForWorkspace(ctx,w);
            IM_CHECK(w.ExecutionState(2)==gfx::PanelState::Failed);IM_CHECK(!w.Refreshing("Pipeline")&&!w.Refreshing("Image"));
            ctx->SetRef("//Problem");ctx->ItemClick("OK");
            w.ConfigureReplayFixture(replay);w.SelectExecution(2,true);WaitForWorkspace(ctx,w);IM_CHECK(w.ExecutionState(2)==gfx::PanelState::Success);
#endif
        };
    }
    if(desktopFixture){
        t=IM_REGISTER_TEST(engine,"integration","locked replay notifies and retries without discarding capture");t->UserData=app;
        t->TestFunc=[](ImGuiTestContext* ctx){
            auto& w=static_cast<App*>(ctx->Test->UserData)->Workspace();w.SetReplayMode(gfx::ReplayMode::Local);w.Open(std::getenv("GFXRECON_GUI_TEST_CAPTURE"));WaitForWorkspace(ctx,w);
#ifdef _WIN32
            _putenv_s("GFXRECON_GUI_TEST_LOCKED_REPLAY","1");
            struct RestoreLockFixture{~RestoreLockFixture(){_putenv_s("GFXRECON_GUI_TEST_LOCKED_REPLAY","");}} restore;
            FrameAction(ctx,"Render frame");WaitForWorkspace(ctx,w);
            ctx->SetRef("//Unlock Android device");IM_CHECK(ctx->ItemExists("Retry replay"));IM_CHECK(ctx->ItemExists("Continue inspecting"));
            IM_CHECK(w.Status().find("test-phone")!=std::string::npos);IM_CHECK(w.FrameStateFor(1)==gfx::PanelState::Failed);IM_CHECK(!w.Refreshing("Image"));
            ctx->Yield(3);const auto width=ImGui::FindWindowByName("Unlock Android device")->Size.x;ctx->Yield(30);
            IM_CHECK(std::abs(ImGui::FindWindowByName("Unlock Android device")->Size.x-width)<1);
            ReviewScreenshot(ctx,"phone-unlock-notice");ctx->ItemClick("Continue inspecting");ctx->Yield(3);
            IM_CHECK(w.CurrentCapture()!=nullptr);FrameAction(ctx,"Render frame");WaitForWorkspace(ctx,w);
            _putenv_s("GFXRECON_GUI_TEST_LOCKED_REPLAY","");ctx->SetRef("//Unlock Android device");ctx->ItemClick("Retry replay");WaitForWorkspace(ctx,w);
            IM_CHECK(w.FrameStateFor(1)==gfx::PanelState::Success);IM_CHECK(w.BaselineImage().Width()>0);
#endif
        };
    }
    if(desktopFixture&&std::getenv("GFXRECON_GUI_VALIDATE_FIXTURE")) {
        t=IM_REGISTER_TEST(engine,"integration","fresh replay enables Khronos validation and reports diagnostics");t->UserData=app;
        t->TestFunc=[](ImGuiTestContext* ctx){
            auto& w=static_cast<App*>(ctx->Test->UserData)->Workspace();
            struct RestoreValidation {
                gfx::Workspace& workspace; bool original; ImGuiTestContext* ctx;
                ~RestoreValidation() {
                    workspace.SetValidationReplayForTests(original);
                    if (const auto* modal = ImGui::GetTopMostPopupModal(); modal &&
                        (std::string_view(modal->Name) == "Settings" || std::string_view(modal->Name) == "Problem")) {
                        ImGui::ClosePopupToLevel(0, true); ctx->Yield(2);
                    }
                }
            } restore{w, w.ValidationReplayForTests(), ctx};
            w.Open(std::getenv("GFXRECON_GUI_TEST_CAPTURE"));WaitForWorkspace(ctx,w);
            ctx->MenuClick("//##MainMenuBar/File/Settings...");ctx->SetRef("//Settings");ctx->ItemClick(SettingsItem(ctx,"Vulkan validation"));ctx->ItemClick("Close");
            FrameAction(ctx,"Render frame");WaitForWorkspace(ctx,w);
            IM_CHECK(w.ValidationReport().is_object());IM_CHECK(w.ValidationReport().value("enabled",false));
            ImGui::SetWindowFocus("Resources");ctx->Yield(3);ctx->SetRef("//Resources");ctx->ItemClick("resource-tabs/Validation");
            IM_CHECK(ctx->ItemExists("resource-tabs/Validation"));ctx->MenuClick("//##MainMenuBar/File/Settings...");ctx->SetRef("//Settings");ctx->ItemClick(SettingsItem(ctx,"Vulkan validation"));ctx->ItemClick("Close");
            FrameAction(ctx,"Render frame");WaitForWorkspace(ctx,w);
        };
    }
    if(desktopFixture) {
        t=IM_REGISTER_TEST(engine,"integration","capture Save As preserves original and updates filename");t->UserData=app;
        t->TestFunc=[](ImGuiTestContext* ctx){
            auto& w=static_cast<App*>(ctx->Test->UserData)->Workspace();
            const auto folder=std::filesystem::temp_directory_path()/("gfx-save-ui-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
            std::filesystem::create_directories(folder);
            const auto original=folder/"source.gfxr";std::filesystem::copy_file(std::filesystem::u8path(std::getenv("GFXRECON_GUI_TEST_CAPTURE")),original);
            w.Open(original.u8string());WaitForWorkspace(ctx,w);const auto hash=gfx::Sha256File(original);
            w.SelectExecution(1);w.LoadShader(w.CurrentCapture()->pipelines.begin()->second.front());WaitForWorkspace(ctx,w);
            const auto selected=w.SelectedEvent();const auto shaderText=w.Editor().GetText();
            tpl::SetSaveDialogOverrideForTests(CaptureSaveDialog);
            struct ResetDialog{~ResetDialog(){tpl::SetSaveDialogOverrideForTests(nullptr);}} reset;
            captureSaveChoice.reset();ctx->MenuClick("//##MainMenuBar/File/Save capture as...");ctx->Yield(2);
            IM_CHECK(w.CurrentCapture()->source==original);IM_CHECK(!w.Busy());
            IM_CHECK(captureSaveDefaultFolder==original.parent_path().u8string());IM_CHECK(captureSaveDefaultName==original.filename().u8string());
            const auto saved=folder/std::filesystem::u8path(u8"renamed capture 中文.gfxr");captureSaveChoice=saved.u8string();
            ctx->MenuClick("//##MainMenuBar/File/Save capture as...");WaitForWorkspace(ctx,w);
            IM_CHECK(w.CurrentCapture()->source==saved);IM_CHECK(gfx::Sha256File(saved)==hash);IM_CHECK(gfx::Sha256File(original)==hash);
            IM_CHECK_EQ(w.SelectedEvent(),selected);IM_CHECK(w.Editor().GetText()==shaderText);
            FrameAction(ctx,"Revert and render baseline");WaitForWorkspace(ctx,w);
            IM_CHECK(w.Status().find("Replay artifacts:")!=std::string::npos);IM_CHECK(w.CurrentCapture()->source==saved);
#ifdef IMGUI_TEMPLATE_OSLAYER_SDL3
            const auto windowId=static_cast<SDL_WindowID>(reinterpret_cast<uintptr_t>(ImGui::GetMainViewport()->PlatformHandle));
            IM_CHECK(std::string(SDL_GetWindowTitle(SDL_GetWindowFromID(windowId))).find(saved.filename().u8string())!=std::string::npos);
#endif
            captureSaveChoice=(folder/"invalid.txt").u8string();ctx->MenuClick("//##MainMenuBar/File/Save capture as...");WaitForWorkspace(ctx,w);
            IM_CHECK(w.CurrentCapture()->source==saved);IM_CHECK(w.Status().find(".gfxr extension")!=std::string::npos);
            IM_CHECK(!std::filesystem::exists(folder/"invalid.txt"));IM_CHECK(gfx::Sha256File(original)==hash);
            ctx->SetRef("//Problem");ctx->ItemClick("OK");
            w.Open(std::getenv("GFXRECON_GUI_TEST_CAPTURE"));WaitForWorkspace(ctx,w);
            IM_CHECK(!std::filesystem::is_symlink(folder)&&std::filesystem::equivalent(folder.parent_path(),std::filesystem::temp_directory_path()));std::filesystem::remove_all(folder);
        };
    }
    if(std::getenv("GFXRECON_GUI_WINDOWS_CAPTURE_EXE")){
        t=IM_REGISTER_TEST(engine,"integration","on-demand game session captures without quitting and opens offline");t->UserData=app;
        t->TestFunc=[](ImGuiTestContext* ctx){
            auto& w=static_cast<App*>(ctx->Test->UserData)->Workspace();
            struct Cleanup {
                gfx::Workspace& workspace;
                ~Cleanup() {
                    workspace.EndCaptureSession(true);
                    for (unsigned attempt=0;attempt<100;++attempt) {
                        const auto state=workspace.LiveState();
                        if (!state || !state->gameRunning) break;
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    }
                }
            } cleanup{w};
            ctx->MenuClick("//##MainMenuBar/File/Capture application...");CaptureTargetAction(ctx,w,"Local Windows");
            ctx->ItemInputValue("##capture-executable",std::getenv("GFXRECON_GUI_WINDOWS_CAPTURE_EXE"));ctx->SetRef("//Capture application");
            ctx->ItemInputValue("##capture-directory",std::getenv("GFXRECON_GUI_LIVE_WORKDIR"));ctx->ItemInputValue("##capture-arguments","");
            ctx->ComboClick("##capture-timing/N frames");ctx->SetRef("//Capture application");ctx->ItemInputValue("##capture-frames",3);ctx->ItemClick("Launch");
            IM_CHECK(WaitLive(ctx,w,[](const auto&s){return s.phase==gfx::LivePhase::Armed;}));
            IM_CHECK(w.LiveState()->captures.empty());ctx->ItemClick("Capture");
            IM_CHECK(WaitLive(ctx,w,[](const auto&s){return s.phase==gfx::LivePhase::Armed&&s.captures.size()==1;}));IM_CHECK(w.LiveState()->gameRunning);
            const auto defaultCapture=w.LiveState()->captures.front();const auto defaultHash=gfx::Sha256File(defaultCapture);
            ctx->ItemClick("**/Save");WaitForWorkspace(ctx,w);IM_CHECK(ctx->ItemExists("**/Save"));
            IM_CHECK((ctx->ItemInfo("**/Save").ItemFlags&ImGuiItemFlags_Disabled)!=0);
            IM_CHECK(gfx::Sha256File(defaultCapture)==defaultHash);IM_CHECK(w.LiveState()->gameRunning);
            ctx->ItemClick("**/Open");WaitForWorkspace(ctx,w);IM_CHECK_EQ(w.CurrentCapture()->frames,3u);IM_CHECK_EQ(w.BaselineImage().Width(),0);
            ctx->MenuClick("//##MainMenuBar/File/Capture application...");EndCaptureChoice(ctx,false);
            IM_CHECK(WaitLive(ctx,w,[](const auto&s){return s.phase==gfx::LivePhase::Ended;}));IM_CHECK(w.LiveState()->gameRunning);
            EndCaptureChoice(ctx,true);IM_CHECK(WaitLive(ctx,w,[](const auto&s){return !s.gameRunning;}));
            ctx->SetRef("//Capture application");ctx->ComboClick("##capture-timing/Manual");ctx->SetRef("//Capture application");ctx->ItemClick("Launch");
            IM_CHECK(WaitLive(ctx,w,[](const auto&s){return s.phase==gfx::LivePhase::Armed;}));ctx->ItemClick("Capture");
            IM_CHECK(WaitLive(ctx,w,[](const auto&s){return s.phase==gfx::LivePhase::Recording;}));EndCaptureChoice(ctx,false);
            IM_CHECK(WaitLive(ctx,w,[](const auto&s){return s.phase==gfx::LivePhase::Ended&&!s.captures.empty();}));IM_CHECK(w.LiveState()->gameRunning);
            EndCaptureChoice(ctx,true);IM_CHECK(WaitLive(ctx,w,[](const auto&s){return !s.gameRunning;}));CloseCaptureControls(ctx);
            ctx->MenuClick("//##MainMenuBar/File/Capture application...");ctx->SetRef("//Capture application");
            IM_CHECK(ctx->ItemExists("**/Save As..."));CloseCaptureControls(ctx);
        };
    }

    if (std::getenv("GFXRECON_GUI_NAVIGATION_JSONL")) {
        t=IM_REGISTER_TEST(engine,"performance","large capture CPU navigation remains responsive without replay");t->UserData=app;
        t->TestFunc=[](ImGuiTestContext* ctx){
            auto& w=static_cast<App*>(ctx->Test->UserData)->Workspace();
            w.Open(std::getenv("GFXRECON_GUI_NAVIGATION_JSONL"));WaitForWorkspace(ctx,w);
            IM_CHECK(w.CurrentCapture()!=nullptr);IM_CHECK(w.CurrentCapture()->events.size()>50000);
            IM_CHECK_EQ(w.ThumbnailCount(),0u);IM_CHECK(!w.HasPendingWork());
            const auto start=std::chrono::steady_clock::now();
            for(size_t index=0;index<std::min<size_t>(120,w.CurrentCapture()->executions.size());++index)w.SelectExecution(index);
            const auto elapsed=std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count();
            ctx->LogInfo("120 draw selections: %.6f seconds",elapsed);IM_CHECK(elapsed<1);
            ImGui::SetWindowFocus("Pipeline");ctx->Yield(60);
            IM_CHECK(!w.Busy());IM_CHECK(!w.HasPendingWork());IM_CHECK_EQ(w.ThumbnailCount(),0u);
        };
    }
    t = IM_REGISTER_TEST(engine, "inspection", "read-only shader representation switches preserve clean state");
    t->UserData = app;
    t->TestFunc = [](ImGuiTestContext* ctx) {
        auto& workspace = static_cast<App*>(ctx->Test->UserData)->Workspace();
        const auto file = std::filesystem::temp_directory_path() / "gfxrecon-ui-representations.frag";
        { std::ofstream out(file); out << "#version 450\nvoid main() {}\n"; }
        workspace.Open(file.u8string()); WaitForWorkspace(ctx, workspace);
        IM_CHECK(!workspace.HasUnsavedEdits());
        const auto original = workspace.Editor().GetText();
        ctx->SetRef("//Shader");
        for (const auto* view : {"SPIR-V assembly", "Debug metadata", "Reconstructed GLSL"}) {
            ctx->ComboClick((std::string("##representation/") + view).c_str());
            IM_CHECK(workspace.Editor().IsReadOnly());
            IM_CHECK(!workspace.HasUnsavedEdits());
        }
        IM_CHECK_EQ(workspace.Editor().GetText(), original);
        // A representation change must not block opening the next document.
        workspace.Open(file.u8string()); WaitForWorkspace(ctx, workspace);
        IM_CHECK(workspace.Status().find("Opened shader document.") != std::string::npos);
        std::filesystem::remove(file);
    };

    t = IM_REGISTER_TEST(engine, "inspection", "large GLSL editor uses custom tokenizer and read-only default");
    t->UserData = app;
    t->TestFunc = [](ImGuiTestContext* ctx) {
        auto* app = static_cast<App*>(ctx->Test->UserData);
        const auto file = std::filesystem::temp_directory_path() / "gfxrecon-ui-large.frag";
        {
            std::ofstream out(file);
            out << "#version 450\n/* multiline\ncomment */\n";
            for (int i = 0; i < 10000; ++i) out << "vec4 value" << i << " = vec4(1.0); // shader\n";
        }
        app->Workspace().Open(file.u8string());
        WaitForWorkspace(ctx, app->Workspace());
        IM_CHECK(!app->Workspace().Busy());
        const double started = ImGui::GetTime();
        ctx->Yield(45);
        ctx->LogInfo("10,000-line editor opened and colored across 45 frames in %.3f seconds", ImGui::GetTime() - started);
        const auto& editor = app->Workspace().Editor();
        IM_CHECK(editor.IsReadOnly());
        IM_CHECK_EQ(editor.GetTotalLines(), 10004);
        IM_CHECK(editor.GetLanguageDefinition().mTokenize != nullptr);
        IM_CHECK(editor.GetLanguageDefinition().mTokenRegexStrings.empty());
        IM_CHECK(editor.GetText().find("comment */") != std::string::npos);
        ctx->SetRef("//Shader");
        ctx->ItemClick("Edit");
        IM_CHECK(!editor.IsReadOnly());
        IM_CHECK(ctx->ItemInfo("More").RectFull.Min.x>ctx->ItemInfo("Edit").RectFull.Min.x);
        IM_CHECK(ctx->ItemInfo("More").RectFull.Max.x<=ctx->ItemInfo("Undo").RectFull.Min.x);
        IM_CHECK((ctx->ItemInfo("Undo").ItemFlags&ImGuiItemFlags_Disabled)!=0);IM_CHECK((ctx->ItemInfo("Redo").ItemFlags&ImGuiItemFlags_Disabled)!=0);
        auto* window = EditorWindow();
        IM_CHECK(window != nullptr);
        ctx->MouseMoveToPos(ImVec2(window->Pos.x + 120, window->Pos.y + 50));
        ctx->MouseClick(ImGuiMouseButton_Left);
        ctx->Yield(3);
        IM_CHECK(GImGui->PlatformImeData.WantTextInput);
        IM_CHECK(GImGui->PlatformImeData.InputLineHeight>0);
        const auto parentScroll=window->ParentWindow->Scroll;const auto parentPos=window->ParentWindow->Pos;
        const auto caret=editor.GetCursorPosition();
        ctx->KeyPress(ImGuiKey_RightArrow);ctx->Yield(3);
        IM_CHECK(editor.GetCursorPosition()!=caret);
        IM_CHECK_EQ(window->ParentWindow->Scroll.x,parentScroll.x);IM_CHECK_EQ(window->ParentWindow->Scroll.y,parentScroll.y);
        IM_CHECK_EQ(window->ParentWindow->Pos.x,parentPos.x);IM_CHECK_EQ(window->ParentWindow->Pos.y,parentPos.y);
        ctx->SetRef("//Shader");ctx->ItemClick("Edit");IM_CHECK(editor.IsReadOnly());
        ctx->ItemClick("Edit");IM_CHECK(!editor.IsReadOnly());
        ctx->MouseMoveToPos(window->InnerRect.GetCenter());ctx->MouseClick(ImGuiMouseButton_Left);ctx->Yield(3);
#ifdef IMGUI_TEMPLATE_OSLAYER_SDL3
        const auto windowId=static_cast<SDL_WindowID>(reinterpret_cast<uintptr_t>(ImGui::GetMainViewport()->PlatformHandle));
        auto* native=SDL_GetWindowFromID(windowId);IM_CHECK(native!=nullptr);
        if(SDL_GetKeyboardFocus()==native)IM_CHECK(SDL_TextInputActive(native));
        ctx->KeyPress(kShortcutModifier|ImGuiKey_End);ctx->KeyPress(ImGuiKey_Enter);
        SDL_Event editing{};editing.type=SDL_EVENT_TEXT_EDITING;editing.edit.windowID=windowId;editing.edit.text="zhong";
        SDL_PushEvent(&editing);ctx->Yield(2);const auto beforeIme=editor.GetText();
        ctx->KeyPress(ImGuiKey_Backspace);ctx->KeyPress(ImGuiKey_Enter);IM_CHECK_EQ(editor.GetText(),beforeIme);
        SDL_Event committed{};committed.type=SDL_EVENT_TEXT_INPUT;committed.text.windowID=windowId;committed.text.text=u8"// native 中文 input";
        committed.common.reserved=os::kSyntheticTextTag;
        SDL_PushEvent(&committed);ctx->Yield(3);IM_CHECK(editor.GetText().find(u8"native 中文 input")!=std::string::npos);
#endif
        ctx->KeyPress(kShortcutModifier | ImGuiKey_End);
        ctx->KeyPress(ImGuiKey_Enter);
        ctx->KeyChars("/* edited");
        ctx->KeyPress(ImGuiKey_Enter);
        ctx->KeyChars("line */");
        ctx->Yield(3);
        IM_CHECK(editor.GetText().find("/* edited\nline */") != std::string::npos);
        ctx->SetRef("//Shader");IM_CHECK((ctx->ItemInfo("Undo").ItemFlags&ImGuiItemFlags_Disabled)==0);
        const auto beforeUndo=editor.GetText();
        ctx->KeyPress(kShortcutModifier | ImGuiKey_Z); ctx->Yield(3);
        IM_CHECK(editor.GetText()!=beforeUndo);
        IM_CHECK((ctx->ItemInfo("Redo").ItemFlags&ImGuiItemFlags_Disabled)==0);
        ctx->KeyPress(PLATFORM_MACOS ? kShortcutModifier | ImGuiMod_Shift | ImGuiKey_Z : kShortcutModifier | ImGuiKey_Y);
        ctx->Yield(3); IM_CHECK_EQ(editor.GetText(),beforeUndo);
        ctx->KeyPress(kShortcutModifier | ImGuiKey_A);
        IM_CHECK(editor.HasSelection());
        ctx->KeyPress(kShortcutModifier | ImGuiKey_C);
        IM_CHECK(editor.GetSelectedText() == ImGui::GetClipboardText());
        ctx->KeyPress(kShortcutModifier | ImGuiKey_X);
        IM_CHECK(editor.GetText().find("line */") == std::string::npos);
        ctx->KeyPress(kShortcutModifier | ImGuiKey_V);
        IM_CHECK(editor.GetText().find("/* edited\nline */") != std::string::npos);
        ctx->SetRef("//Shader");
        ShaderAction(ctx, "Revert text");
        IM_CHECK(editor.GetText().find("/* edited") == std::string::npos);
        std::filesystem::remove(file);
    };

    t=IM_REGISTER_TEST(engine,"shell","Settings keeps user size while tab content scrolls");t->UserData=app;
    t->TestFunc=[](ImGuiTestContext* ctx){
        ctx->MenuClick("//##MainMenuBar/File/Settings...");ctx->SetRef("//Settings");ctx->Yield(3);
        auto* dialog=ctx->WindowInfo("//Settings").Window;IM_CHECK(dialog!=nullptr);if(!dialog)return;
        const auto original=dialog->Size;
        const auto sameSize=[](ImVec2 a,ImVec2 b){return std::abs(a.x-b.x)<1&&std::abs(a.y-b.y)<1;};
        IM_CHECK((dialog->Flags&(ImGuiWindowFlags_AlwaysAutoResize|ImGuiWindowFlags_NoResize))==0);
        ctx->ItemClick("settings-tabs/Tools and devices");ctx->Yield(3);
        ctx->ItemOpen(SettingsItem(ctx,"Available operations"));ctx->ItemOpen(SettingsItem(ctx,"Tool configuration"));ctx->Yield(3);
        IM_CHECK(sameSize(dialog->Size,original));
        const ImVec2 requested(original.x-60,original.y-100);
        ctx->WindowResize("//Settings",requested);ctx->Yield(3);const auto resized=dialog->Size;
        IM_CHECK(resized.x<original.x-30&&resized.y<original.y-50);
        auto* content=ctx->WindowInfo("//Settings/settings-content").Window;
        IM_CHECK(content!=nullptr);if(!content)return;
        IM_CHECK(content->ScrollMax.y>0);
        ctx->MouseMoveToPos(content->InnerRect.GetCenter());ctx->MouseWheelY(-8);ctx->Yield(5);
        IM_CHECK(content->Scroll.y>0);IM_CHECK(sameSize(dialog->Size,resized));
        const auto close=ctx->ItemInfo("Close").RectFull;
        IM_CHECK(close.Min.y>=dialog->Pos.y&&close.Max.y<=dialog->Pos.y+dialog->Size.y);
        ReviewScreenshot(ctx,"settings-tools");
        ctx->ItemClick("settings-tabs/General");ctx->Yield(3);IM_CHECK(sameSize(dialog->Size,resized));
        ctx->ItemClick("settings-tabs/Tools and devices");ctx->Yield(3);IM_CHECK(sameSize(dialog->Size,resized));
        ctx->ItemClick("Close");ctx->MenuClick("//##MainMenuBar/File/Settings...");ctx->SetRef("//Settings");ctx->Yield(3);
        IM_CHECK(sameSize(dialog->Size,resized));ctx->WindowResize("//Settings",original);ctx->ItemClick("Close");
    };

    t=IM_REGISTER_TEST(engine,"shell","settings owns tools and Events selects the shared replay device");t->UserData=app;
    t->TestFunc=[](ImGuiTestContext* ctx){
        auto& w=static_cast<App*>(ctx->Test->UserData)->Workspace();WaitForWorkspace(ctx,w);
        const auto adb=w.ConfiguredTools().at("adb");
        struct Restore{gfx::Workspace& w;std::string adb;~Restore(){w.ConfigureAdbFixture(adb);w.SetReplayDevicesForTests({});w.SetReplayMode(gfx::ReplayMode::Automatic);}} restore{w,adb};
        w.RequestTools();ctx->Yield(3);ctx->SetRef("//Settings");
        IM_CHECK(ctx->ItemExists("settings-tabs/Tools and devices"));
        ctx->ItemOpen(SettingsItem(ctx,"Tool configuration"));IM_CHECK(ctx->ItemExists(SettingsItem(ctx,"adb")));IM_CHECK(ctx->ItemExists(SettingsItem(ctx,"astcenc")));
        IM_CHECK(!ctx->ItemExists("##replay-device"));ReviewScreenshot(ctx,"settings-tools");ctx->ItemClick("Close");
        w.ConfigureAdbFixture("");WaitForWorkspace(ctx,w);
        w.SetReplayDevicesForTests({{"phone-a","device","model:Fixture"},{"phone-b","unauthorized",""}});
        ctx->SetRef("//Events");
        const auto perf=ctx->ItemInfo("##event-perf"),phone=ctx->ItemInfo("##event-replay-device");
        IM_CHECK_EQ(perf.RectFull.GetWidth(),phone.RectFull.GetWidth());IM_CHECK(phone.RectFull.Min.x>=perf.RectFull.Max.x);
        ctx->ItemClick("##event-replay-device");ctx->Yield(3);ctx->SetRef("//Replay device");
        IM_CHECK((ctx->ItemInfo("phone-b (unauthorized)").ItemFlags&ImGuiItemFlags_Disabled)!=0);
        ctx->ItemClick("phone-a (device)");IM_CHECK_EQ(w.ReplayDeviceLabel(),"Android phone-a");
        const auto preferences=w.PreferencesPathForTests();
        {std::ifstream file(preferences);const auto j=gfx::Json::parse(file);IM_CHECK_EQ(j.at("android_serial").get<std::string>(),"phone-a");IM_CHECK_EQ(j.at("replay_mode").get<int>(),2);}
        ReviewScreenshot(ctx,"replay-device");ctx->ItemClick("Close");ctx->SetRef("//Events");
        ctx->MouseMove("##event-replay-device");ctx->SleepNoSkip(ImGui::GetStyle().HoverDelayNormal+.2f,1.0f/60);
        IM_CHECK(VisibleUiText(ctx).find("Android phone-a")!=std::string::npos);
        ctx->ItemClick("##event-replay-device");ctx->SetRef("//Replay device");ctx->ItemClick(gfx::LocalReplayLabel());
        IM_CHECK_EQ(w.ReplayDeviceLabel(),gfx::LocalReplayLabel());ctx->ItemClick("Close");
        ctx->SetRef("//Events");ctx->ItemClick("##event-replay-device");ctx->SetRef("//Replay device");
        ctx->ItemClick("Android (single authorized phone)");ctx->ItemClick("Automatic (based on capture)");ctx->ItemClick("Close");
    };

    t = IM_REGISTER_TEST(engine, "inspection", "missing optional tools preserve offline inspection");
    t->UserData = app;
    t->TestFunc = [](ImGuiTestContext* ctx) {
        auto& workspace = static_cast<App*>(ctx->Test->UserData)->Workspace();
        const auto tools = workspace.ConfiguredTools();
        workspace.RequestTools(); ctx->Yield(2); ctx->SetRef("//Settings");
        ctx->ItemOpen(SettingsItem(ctx,"Tool configuration"));
        for (const auto* name : {"replay", "compiler", "validator", "extract", "disassembler"}) ctx->ItemInputValue(SettingsItem(ctx,name), "");
        ctx->ItemClick("Close");
        const auto file = std::filesystem::temp_directory_path() / "gfxrecon-offline.jsonl";
        { std::ofstream out(file); out << R"({"index":1,"function":{"name":"vkCmdDraw","args":{"vertexCount":3}}})"; }
        workspace.Open(file.u8string());
        WaitForWorkspace(ctx, workspace);
        IM_CHECK_EQ(workspace.CurrentCapture()->events.size(), 1);
        IM_CHECK_EQ(workspace.CurrentCapture()->ReadEvent(0)["function"]["args"]["vertexCount"].get<int>(), 3);
        ctx->SetRef("//Frames");
        IM_CHECK(!ctx->ItemExists("Render frame"));
        if (const auto screenshot = std::getenv("GFXRECON_GUI_SCREENSHOT")) {
            ImGui::SetWindowFocus("Frames"); ctx->Yield(3);
            const auto base = std::filesystem::u8path(screenshot);
            const auto pending = base.parent_path() / (base.stem().u8string() + "-pending.png");
            const auto* viewport = ImGui::GetMainViewport(); ctx->CaptureReset();
            ctx->CaptureArgs->InCaptureRect = ImRect(viewport->Pos, ImVec2(viewport->Pos.x + viewport->Size.x, viewport->Pos.y + viewport->Size.y));
            std::snprintf(ctx->CaptureArgs->InOutputFile, sizeof(ctx->CaptureArgs->InOutputFile), "%s", pending.u8string().c_str());
            IM_CHECK(ctx->CaptureScreenshot());
        }
        workspace.RequestTools(); ctx->Yield(2); ctx->SetRef("//Settings");
        ctx->ItemOpen(SettingsItem(ctx,"Tool configuration"));
        for (const auto* name : {"replay", "compiler", "validator", "extract", "disassembler"}) ctx->ItemInputValue(SettingsItem(ctx,name), tools.at(name).c_str());
        ctx->ItemClick(SettingsItem(ctx,"Save tool paths"));
        ctx->ItemClick("Close"); std::filesystem::remove(file);
    };

    if (std::getenv("GFXRECON_GUI_STRESS_CAPTURE")) {
        t = IM_REGISTER_TEST(engine, "inspection", "100k import remains responsive cancels and pages cached records");
        t->UserData = app;
        t->TestFunc = [](ImGuiTestContext* ctx) {
            auto& workspace = static_cast<App*>(ctx->Test->UserData)->Workspace();
            const auto token = std::chrono::steady_clock::now().time_since_epoch().count();
            const auto file = std::filesystem::temp_directory_path() / ("gfxrecon-stress-" + std::to_string(token) + ".jsonl");
            {
                std::ifstream source(std::filesystem::u8path(std::getenv("GFXRECON_GUI_STRESS_CAPTURE")), std::ios::binary);
                std::ofstream copy(file, std::ios::binary);
                copy << "{\"header\":{\"test-run\":\"" << token << "\"}}\n" << source.rdbuf();
            }
            const auto previous = workspace.CurrentCapture();
            workspace.Open(file.u8string());
            const auto started = std::chrono::steady_clock::now();
            ctx->KeyPress(kShortcutModifier | ImGuiKey_P);
            ctx->SetRef("//Command Palette"); IM_CHECK(ctx->ItemExists("##filter"));
            const auto response = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
            ctx->LogInfo("Import input response %.2f ms", response); IM_CHECK(response < 1000);
            ctx->KeyPress(ImGuiKey_Escape);
            IM_CHECK(workspace.Busy());
            IM_CHECK(workspace.StateFor("Events") == gfx::PanelState::Running);
            ctx->MenuClick("//##MainMenuBar/File/Cancel current operation");
            WaitForWorkspace(ctx, workspace);
            IM_CHECK(!workspace.Busy()); IM_CHECK(workspace.CurrentCapture() == previous);
            IM_CHECK(workspace.StateFor("Events") == gfx::PanelState::Inactive);
            workspace.Open(file.u8string());
            WaitForWorkspace(ctx, workspace);
            IM_CHECK(workspace.CurrentCapture() != nullptr);
            IM_CHECK_EQ(workspace.CurrentCapture()->events.size(), 100000);
            ctx->SetRef("//Events"); ToggleSubmitted(ctx);
            ctx->ItemInputValue("##event-filter", "100000");
            auto* eventWindow = ctx->WindowInfo("//Events/event-list").Window;
            ctx->SetRef(eventWindow);
            const int last = 99999;
            const auto rowId = ImHashData(&last, sizeof(last), eventWindow->ID);
            ctx->ItemClick(ImHashStr("100000  vkCmdSetViewport", 0, rowId));
            IM_CHECK_EQ(workspace.CurrentCapture()->ReadEvent(workspace.SelectedEvent())["index"].get<uint64_t>(), 100000ull);
            workspace.Open(file.u8string());
            WaitForWorkspace(ctx, workspace);
            IM_CHECK(workspace.Status().find("Loaded cached index:") != std::string::npos);
            ctx->SetRef("//Events"); ctx->ItemInputValue("##event-filter", ""); ToggleSubmitted(ctx);
            std::filesystem::remove(file);
        };
    }
}

} // namespace tpl
