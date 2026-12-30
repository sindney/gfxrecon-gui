#include "gui/workspace.h"
#include "gui/refresh_overlay.h"
#include <algorithm>
namespace gfx {
namespace {
bool MeshInstanceInput(uint32_t& instance, bool enabled) {
    if(ImGui::GetContentRegionAvail().x>240.0f)ImGui::SameLine();
    ImGui::SetNextItemWidth(80);
    ImGui::BeginDisabled(!enabled);
    const bool changed=ImGui::InputScalar("Instance",ImGuiDataType_U32,&instance);
    ImGui::EndDisabled();
    return changed;
}
}
void Workspace::DrawMesh() {
    if (focusMesh_) {
        ImGui::SetNextWindowFocus(); focusMesh_ = false;
        if (meshGeneration_ != selectionGeneration_) {
            meshRequestGeneration_ = 0;
            if (Busy() && autoReplayRunning_ && jobExecution_<0) cancel_ = true;
        }
    }
    if (!ImGui::Begin("Mesh", nullptr, ImGuiWindowFlags_NoScrollWithMouse)) { ImGui::End(); return; }
    if (capture_ && capture_->IsD3D12()) {
        const auto* execution=selectedExecution_>=0?&capture_->executions.at(selectedExecution_):nullptr;
        const auto* event=execution?&capture_->events.at(execution->event):nullptr;
        const bool direct=event&&(event->name=="DrawInstanced"||event->name=="DrawIndexedInstanced");
        const bool current=event&&dumpExecution_==selectedExecution_&&dumpBlock_==event->block;
        const bool canReplay=direct&&execution->d3d12Dump&&capture_->source.extension()==".gfxr"&&
            !CaptureSessionActive()&&ToolAvailable("d3d12_tools")&&!blockedReplay_;
        {
            RefreshOverlay refresh(Refreshing("Mesh"));
            ImGui::BeginDisabled(Busy()||pendingDraw_||!canReplay);
            if(ImGui::Button("Reload mesh")){
                previewPaused_=false;
                ReplayFrame(true);
            }
            ImGui::EndDisabled();
            const auto instances=event&&event->drawCounts?event->drawCounts->instances:0;
            if(MeshInstanceInput(meshInstance_,!Busy()&&!pendingDraw_&&current&&direct&&instances>=2)){
                meshInstance_=std::min(meshInstance_,instances-1);
                const auto capture=capture_;const auto resources=resources_;const auto occurrence=selectedExecution_;
                const auto generation=selectionGeneration_;const auto instance=meshInstance_;const auto target=lastReplayTarget_;
                meshGeneration_=0;
                Start("Reading D3D12 input instance",[this,capture,resources,occurrence,generation,instance,target]{
                    WorkspaceResult result;result.selectionGeneration=generation;
                    result.mesh=std::make_shared<MeshData>(ReadD3D12MeshData(*capture,occurrence,resources,instance,&cancel_));
                    result.mesh->target=target;
                    result.message="D3D12 input geometry ready";return result;
                },JobKind::Resource);
            }
            ImGui::TextDisabled("Local (input)");
            ImGui::SetItemTooltip("Post-VS evaluation is unavailable for D3D12.");
            if(event&&event->drawCounts&&event->drawCounts->triangles)
                ImGui::Text("Submitted triangles: %llu",static_cast<unsigned long long>(*event->drawCounts->triangles));
            if(meshGeneration_==selectionGeneration_&&mesh_.InputVertexCount())
                mesh_.Draw([](const std::string& detail){ImGui::TextWrapped("%s",detail.c_str());},false);
            else if(meshGeneration_==selectionGeneration_&&!mesh_.Diagnostic().empty())
                ImGui::TextWrapped("%s",mesh_.Diagnostic().c_str());
            else if(!event)ImGui::TextWrapped("Select a submitted draw to inspect its geometry.");
            else if(event->name=="ExecuteIndirect")ImGui::TextWrapped("Indirect geometry and counts require command argument readback.");
            else if(!direct)ImGui::TextWrapped("This execution has no supported direct vertex input.");
            else if(CaptureSessionActive())ImGui::TextWrapped("End the live capture session before replaying mesh inputs.");
            else if(blockedReplay_)ImGui::TextWrapped("Resolve the replay problem before reloading the mesh.");
            else if(Busy()||pendingDraw_)ImGui::TextDisabled("Reading selected draw geometry...");
            else if(canReplay)ImGui::TextWrapped("Select Reload mesh to read this draw's input geometry.");
            else ImGui::TextWrapped("%s",execution->unavailable.empty()?"Mesh readback requires the original capture and an available local D3D12 replay backend.":execution->unavailable.c_str());
        }
        ImGui::End();return;
    }
    if (capture_ && capture_->IsGlTrace()) {
        const bool device = capture_->IsGles();
        if(selectedExecution_<0){ImGui::TextWrapped("Select an OpenGL draw to inspect its input geometry.");ImGui::End();return;}
        if(dumpExecution_!=selectedExecution_||glesState_.empty()){ImGui::TextWrapped("%s",Busy()||pendingDraw_?"Reading selected geometry...":"Replay the selected draw to read its geometry.");ImGui::End();return;}
        const auto info=glesState_.value("mesh",Json::object());const auto reason=info.value("unavailable",std::string{});
        if(info.empty()||!reason.empty()){ImGui::TextWrapped("%s",reason.empty()?"This replay did not include input geometry metadata.":reason.c_str());ImGui::End();return;}
        ImGui::BeginDisabled(Busy());
        if(ImGui::Button("Reload mesh"))meshRequestGeneration_=meshGeneration_=0;
        ImGui::EndDisabled();
        if(MeshInstanceInput(meshInstance_,!Busy()))meshRequestGeneration_=meshGeneration_=0;
        const auto instances=info.value("instance_count",uint64_t{1});if(instances)meshInstance_=uint32_t(std::min<uint64_t>(meshInstance_,instances-1));
        const auto post=info.value("post_vs",Json::object());
        const auto request = std::make_pair(selectionGeneration_, meshInstance_);
        const auto fetchPostVs = [&] {
            glesPostVsRequest_ = request;
            ReplayGlesFrame(0, selectedExecution_, Json::object(), {}, true);
        };
        if (device) {
            ImGui::BeginDisabled(Busy()||pendingDraw_);
            if(ImGui::Button("Fetch post-VS")){fetchPostVs();ImGui::EndDisabled();ImGui::End();return;}
            ImGui::EndDisabled();
            if(!Busy()&&!pendingDraw_&&glesPostVsRequest_!=request&&post.value("available",false)&&post.value("instance",UINT32_MAX)!=meshInstance_){
                fetchPostVs();ImGui::TextDisabled("Reading transformed positions for this instance on the device...");ImGui::End();return;
            }
        }
        if(!Busy()&&!pendingDraw_&&meshRequestGeneration_!=selectionGeneration_&&!resources_.empty()){
            meshRequestGeneration_=selectionGeneration_;const auto generation=selectionGeneration_;const auto state=glesState_;const auto directory=resources_.front().file.parent_path();const auto instance=meshInstance_;
            Start("Reading OpenGL input mesh",[state,directory,instance,generation]{WorkspaceResult result;result.selectionGeneration=generation;result.meshPreview=true;
                result.mesh=std::make_shared<MeshData>(ReadGlesMeshData(state,directory,instance));result.message="OpenGL input geometry ready";return result;},JobKind::Resource);
        }
        if (meshGeneration_ == selectionGeneration_) {
            mesh_.Draw([&](const std::string& message) {
                if (mesh_.ScreenSpaceSelected() && !mesh_.ScreenVertexCount()) {
                    if (glesPostVsRequest_ != request || Busy())
                        ImGui::TextDisabled("Reading transformed positions on the device...");
                    else
                        ImGui::TextWrapped("%s", message.c_str());
                } else {
                    ReportProblem("Mesh view unavailable", message, "gles-mesh");
                }
            }, device);
            glesMeshScreen_ = mesh_.ScreenSpaceSelected();
            if (device && glesMeshScreen_ && !mesh_.ScreenVertexCount() && !Busy() && !pendingDraw_ &&
                glesPostVsRequest_ != request) fetchPostVs();
        }
        else ImGui::TextDisabled("%s",Busy()?"Decoding actual replayed vertex/index buffers...":"Input geometry not loaded");
        ImGui::End(); return;
    }
    if (!capture_ || selectedExecution_ < 0) { ImGui::TextDisabled("Select a submitted draw to inspect its geometry."); ImGui::End(); return; }
    if (CaptureSessionActive()) {
        ReportProblem("Mesh preview unavailable","End the live capture session to replay mesh inputs. The game can keep running.","mesh-session");
        ImGui::End(); return;
    }
    const auto& event = capture_->events[selectedEvent_];
    if (!SupportsMeshDraw(event.name)) { ReportProblem("Mesh preview unavailable","This draw path is not supported by the mesh preview yet.","mesh-path"); ImGui::End(); return; }
    { RefreshOverlay refresh(Refreshing("Mesh"));
    ImGui::BeginDisabled(Busy());
    if (ImGui::Button("Reload mesh")) { meshRequestGeneration_ = meshGeneration_ = 0; previewPaused_ = false; }
    ImGui::EndDisabled();
    if (MeshInstanceInput(meshInstance_,!Busy())) meshRequestGeneration_ = meshGeneration_ = 0;
    if (!blockedReplay_ && !Busy() && !pendingDraw_ && !deferredJob_ && !previewPaused_ && meshRequestGeneration_ != selectionGeneration_ && ExecutionState(static_cast<size_t>(selectedExecution_))!=PanelState::Running) {
        meshRequestGeneration_ = selectionGeneration_; meshDiagnostic_.clear(); ReplayFrame(true, false, 0, false, true);
        autoReplayRunning_ = Busy(); currentReplayFrame_ = 0;
    }
    if (meshGeneration_ == selectionGeneration_) mesh_.Draw([this](const std::string& message){ReportProblem("Mesh preview unavailable",message,"mesh-preview");});
    else if (Busy()) ImGui::TextDisabled("Reading selected draw geometry through replay...");
    else if (!meshDiagnostic_.empty()) ReportProblem("Mesh preview unavailable",meshDiagnostic_,"mesh-readback");
    else ImGui::TextDisabled(previewPaused_?"Mesh readback is paused.":"Select a draw or Reload mesh to read its geometry.");
    }
    ImGui::End();
}
}
