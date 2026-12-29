#include "gui/workspace.h"
#include "gui/refresh_overlay.h"
#include "gui/inspection_widgets.h"
#include <algorithm>
#include <set>
#include <tuple>
#include <imgui_internal.h>

namespace gfx {
namespace {
using inspection::Properties;
using inspection::Records;

}
void Workspace::JumpToPipeline(uint64_t pipeline) {
    if (!capture_ || !capture_->pipelineInfo.count(pipeline)) return;
    if(capture_->IsGlTrace()){
        for(size_t i=0;i<capture_->executions.size();++i)if(capture_->events[capture_->executions[i].event].pipeline==pipeline){SelectExecution(i,true);focusPipeline_=true;return;}
        return;
    }
    inspectedPipeline_ = pipeline; focusPipeline_ = true;
}
void Workspace::DrawPipeline() {
    if(focusPipeline_){ImGui::SetNextWindowFocus();focusPipeline_=false;}
    if(!ImGui::Begin("Pipeline")){ImGui::End();return;}
    if(!capture_){ImGui::TextDisabled("Select an event to inspect its pipeline.");ImGui::End();return;}
    if (capture_->IsD3D12()) {
        const auto* execution = selectedExecution_ >= 0 ? &capture_->executions.at(selectedExecution_) : nullptr;
        const auto* state = execution && execution->d3d12State ? execution->d3d12State.get() : nullptr;
        const auto pipeline = inspectedPipeline_ ? inspectedPipeline_ : state ? state->value("pipeline", uint64_t{0}) : 0;
        if (ImGui::BeginCombo("##pipeline", ("Pipeline state " + std::to_string(pipeline)).c_str())) {
            for (const auto& entry : capture_->pipelineInfo)
                if (ImGui::Selectable(std::to_string(entry.first).c_str(), entry.first == pipeline)) JumpToPipeline(entry.first);
            if (ImGui::Selectable("Selected execution", !inspectedPipeline_)) inspectedPipeline_ = 0;
            ImGui::EndCombo();
        }
        const auto stages = capture_->pipelines.find(pipeline);
        if (stages != capture_->pipelines.end()) for (const auto& stage : stages->second) {
            ImGui::PushID(stage.stage.c_str());
            if (ImGui::Button(("View " + stage.stage + " bytecode").c_str())) LoadShader(stage);
            ImGui::PopID();
        }
        const auto info = capture_->pipelineInfo.find(pipeline);
        if (info != capture_->pipelineInfo.end() && info->second.is_object() && ImGui::CollapsingHeader("Pipeline state", ImGuiTreeNodeFlags_DefaultOpen))
            Records("D3D12 pipeline", info->second);
        if (state && ImGui::CollapsingHeader("Selected execution bindings", ImGuiTreeNodeFlags_DefaultOpen)) Records("D3D12 bindings", *state);
        if (execution && dumpExecution_==selectedExecution_ && ImGui::CollapsingHeader("D3D12 resources", ImGuiTreeNodeFlags_DefaultOpen)) {
            for (size_t n=0;n<resources_.size();++n) {
                const auto& resource=resources_[n];const auto& m=resource.metadata;
                std::string label=resource.role+" "+std::to_string(m.value("resource_id",uint64_t{0}));
                if(m.contains("root_parameter"))label+=" | "+m.value("stage","")+" root "+m.at("root_parameter").dump();
                if(m.contains("descriptor_range"))label+=" range "+m.at("descriptor_range").dump();
                if(m.contains("descriptor_index"))label+=" ["+m.at("descriptor_index").dump()+"]";
                ImGui::PushID(static_cast<int>(n));
                if(ImGui::Selectable(label.c_str()))OpenResource(resource);
                ImGui::PopID();
            }
        }
        if (!state) ImGui::TextDisabled("Select an executed D3D12 draw or dispatch to inspect its bindings.");
        ImGui::End();
        return;
    }
    const bool gles=capture_->IsGlTrace();
    if(gles&&(selectedExecution_<0||dumpExecution_!=selectedExecution_||glesState_.empty())){
        const char* message = "Select a draw to inspect its replayed pipeline.";
        if(Busy()||pendingDraw_)message = "Reading selected pipeline state...";
        else if(capture_->IsDesktopGl()&&selectedExecution_>=0&&ExecutionState(selectedExecution_)==PanelState::Success)
            message = "Draw inspection requires the Inspector glretrace and an OpenGL 3.3 or newer replay context.";
        { RefreshOverlay refresh(Refreshing("Pipeline")); ImGui::TextWrapped("%s",message); }
        ImGui::End();
        return;
    }
    {
    RefreshOverlay refresh(Refreshing("Pipeline"));
    const auto& event=capture_->events[selectedEvent_];uint64_t pipeline=inspectedPipeline_?inspectedPipeline_:event.pipeline;
    const bool separate=gles&&glesState_.at("program").value("binding_kind",std::string{})=="program_pipeline";
    if(separate)pipeline=glesState_.at("program").value("trace_pipeline",uint64_t{0});
    else if(capture_->IsDesktopGl())pipeline=glesState_.at("program").value("trace_program",uint64_t{0});
    const auto execution=selectedExecution_>=0&&(gles||pipeline==event.pipeline)?&capture_->executions.at(selectedExecution_):nullptr;
    ImGui::SetNextItemWidth(240);
    if(ImGui::BeginCombo("##pipeline",((separate?"Program pipeline ":gles?"Program ":"Pipeline ")+std::to_string(pipeline)).c_str())){
        std::vector<uint64_t> ids;if(separate)ids.push_back(pipeline);else for(const auto& item:capture_->pipelines)ids.push_back(item.first);
        ImGuiListClipper clip;clip.Begin(static_cast<int>(ids.size()));
        while(clip.Step())for(int i=clip.DisplayStart;i<clip.DisplayEnd;++i){const auto id=ids[i];const auto object=gles?capture_->objects.end():capture_->objects.find(id);
            const auto name=std::to_string(id)+(object!=capture_->objects.end()&&!object->second.name.empty()?"  "+object->second.name:"");
            if(ImGui::Selectable(name.c_str(),id==pipeline)&&id!=pipeline)JumpToPipeline(id);
        }ImGui::EndCombo();
    }
    ImGui::SameLine();if(gles)ImGui::TextDisabled("Call %llu",glesState_.at("call").get<uint64_t>());else ImGui::TextDisabled("Block %llu | submit %llu",event.block,execution?execution->submit:0);
    const auto found=capture_->pipelineInfo.find(pipeline);Json info=found==capture_->pipelineInfo.end()?Json::object():found->second;
    Json state=pipeline==event.pipeline&&event.state?*event.state:Json::object();
    std::vector<ShaderStage> glesStages;if(gles)BuildGlesPipelineView(info,state,glesStages);
    const auto stages=capture_->pipelines.find(pipeline);
    const char* keys[]={"","VERTEX","TESSELLATION_CONTROL","TESSELLATION_EVALUATION","GEOMETRY","","FRAGMENT","","COMPUTE"};
    auto stageFor=[&](int index)->const ShaderStage*{const auto* list=gles?&glesStages:stages!=capture_->pipelines.end()?&stages->second:nullptr;if(list&&*keys[index])for(const auto& stage:*list)if(stage.stage.find(keys[index])!=std::string::npos)return &stage;return nullptr;};
    const bool compute=stageFor(8)!=nullptr;
    if(compute&&pipelineView_!=8)pipelineView_=8;
    else if(!compute&&pipelineView_==8)pipelineView_=6;
    std::array<bool,9> activeStages{};
    for(int i=0;i<9;++i)activeStages[i]=i==0||i==5||i==7?!compute:stageFor(i)!=nullptr;
    const bool changedStage=inspection::StageFlow(pipelineView_,activeStages);
    if(changedStage)ImGui::SetNextWindowScroll(ImVec2(0,0));
    ImGui::BeginChild("stage-details");
    const char* headings[]={"Vertex input","Vertex shader","Tessellation control","Tessellation evaluation","Geometry shader","Rasterizer","Fragment shader","Framebuffer / output merger","Compute shader"};
    ImGui::SeparatorText(headings[std::clamp(pipelineView_,0,8)]);
    auto section=[&](const char* name,const Json& values){if(ImGui::CollapsingHeader(name,ImGuiTreeNodeFlags_DefaultOpen))Records(name,values);};
    auto number=[](const Json& value,const char* key)->uint64_t{const auto it=value.find(key);return it!=value.end()&&it->is_number()?it->get<uint64_t>():0;};
    auto bufferRows=[&](const char* heading,const std::vector<const ResourceArtifact*>& rows){
        if(!ImGui::CollapsingHeader(heading,ImGuiTreeNodeFlags_DefaultOpen))return;
        auto ordered=rows;std::stable_sort(ordered.begin(),ordered.end(),[&](const auto* a,const auto* b){return std::make_tuple(number(a->metadata,"set"),number(a->metadata,"binding"),number(a->metadata,"vertexBufferBinding"),number(a->metadata,"arrayIndex"))<std::make_tuple(number(b->metadata,"set"),number(b->metadata,"binding"),number(b->metadata,"vertexBufferBinding"),number(b->metadata,"arrayIndex"));});
        if(rows.empty()){ImGui::TextDisabled("None bound / no readable data");return;}
        if(ImGui::BeginTable(heading,5,ImGuiTableFlags_RowBg|ImGuiTableFlags_Resizable|ImGuiTableFlags_BordersInnerV)){
            for(auto* name:{gles?"Binding":"Set / binding","Buffer","Offset","Bytes","Go"})ImGui::TableSetupColumn(name);ImGui::TableHeadersRow();
            int row=0;for(const auto* asset:ordered){const auto& m=asset->metadata;ImGui::PushID(row++);ImGui::TableNextRow();ImGui::TableNextColumn();
                if(gles)ImGui::TextUnformatted(info.value("bufferBindings",Json::object()).value(asset->file.u8string(),std::string("Unknown")).c_str());else if(m.value("category","")=="mesh")ImGui::Text("%llu",number(m,"vertexBufferBinding"));else ImGui::Text("%llu / %llu [%llu]",number(m,"set"),number(m,"binding"),number(m,"arrayIndex"));ImGui::TableNextColumn();
                const auto id=number(m,"bufferId");const auto object=gles?capture_->objects.end():capture_->objects.find(id);const auto name=object!=capture_->objects.end()&&!object->second.name.empty()?object->second.name:std::to_string(id);
                if(ImGui::Selectable(name.c_str()))OpenResource(*asset);if(gles)ImGui::SetItemTooltip("Replay buffer %llu; original trace object names remain separate",id);ImGui::TableNextColumn();ImGui::Text("%llu",number(m,"offset"));ImGui::TableNextColumn();ImGui::Text("%llu",asset->size);ImGui::TableNextColumn();
                if(ImGui::SmallButton("View"))OpenResource(*asset);ImGui::PopID();
            }ImGui::EndTable();
        }
    };
    const bool current=execution&&dumpExecution_==selectedExecution_&&dumpBlock_==event.block;
    if(pipelineView_==0){
        if(ImGui::Button("Mesh"))focusMesh_=true;
        const auto input=info.value("pVertexInputState",Json::object());
        section("Attributes",input.value("pVertexAttributeDescriptions",Json{}));section("Bindings",input.value("pVertexBindingDescriptions",Json{}));
        std::vector<const ResourceArtifact*> vertex,index;
        if(current)for(const auto& asset:resources_)if(asset.file.extension()==".bin"&&asset.metadata.value("category","")=="mesh"){
            (asset.role=="indexBuffer"?index:vertex).push_back(&asset);
        }
        bufferRows("Vertex buffers",vertex);bufferRows("Index buffer",index);
        section("Input assembly",info.value("pInputAssemblyState",Json{}));
    }else if(pipelineView_==5){
        section("Rasterization",info.value("pRasterizationState",Json{}));
        section("Viewports",state.value("viewports",Json{}));section("Scissors",state.value("scissors",Json{}));
        section("Multisample",info.value("pMultisampleState",Json{}));
    }else if(pipelineView_==7){
        ImGui::SeparatorText("Render targets");
        if(current)DrawStageImages("",true);else ImGui::TextDisabled("Select a submitted draw for attachment readback.");
        section("Blend",info.value("pColorBlendState",Json{}));section("Depth / stencil",info.value("pDepthStencilState",Json{}));
    }else if(const auto* stage=stageFor(pipelineView_)){
        if(gles){const auto name=inspection::StageName(stage->stage);ImGui::Text("Program %llu | entry %s",info.at("stagePrograms").at(name).value("program",uint64_t{0}),stage->entry.c_str());}
        else ImGui::Text("Module %llu | entry %s",stage->module,stage->entry.c_str());ImGui::SameLine();
        if(ImGui::Button("View shader"))LoadShader(*stage);
        const auto stageName=pipelineView_==1?"vertex":pipelineView_==6?"fragment":pipelineView_==8?"compute":pipelineView_==2?"tessellationControl":pipelineView_==3?"tessellationEvaluation":"geometry";
        ImGui::SeparatorText("Resources");if(current)DrawStageImages(stageName,false);else ImGui::TextDisabled("Select a submitted draw for resource readback.");
        std::vector<const ResourceArtifact*> uniform,storage;
        if(current)for(const auto& asset:resources_)if(asset.file.extension()==".bin"&&asset.metadata.value("category","")=="input"&&inspection::ReferencedBy(asset.metadata,stageName)){
            (asset.role=="storageBuffer"||asset.metadata.value("type",std::string{}).find("STORAGE")!=std::string::npos?storage:uniform).push_back(&asset);
        }
        bufferRows("Uniform buffers",uniform);bufferRows("Storage buffers",storage);
        if(ImGui::CollapsingHeader("Samplers",ImGuiTreeNodeFlags_DefaultOpen))DrawStageSamplers(*stage,execution);
        if(gles){
            if(ImGui::CollapsingHeader("Uniform values")){Json values=Json::array();const auto& root=glesState_.value("effective_program",glesState_.at("program"));const Json* executable=&root;
                if(root.contains("stage_programs")&&root.at("stage_programs").contains(stageName))executable=&root.at("executables").at(root.at("stage_programs").at(stageName).get<std::string>());
                for(const auto& value:executable->value("uniforms",Json::array()))if(inspection::ReferencedBy(value,stageName))values.push_back({{"Name",value.value("name",Json{})},{"Type",value.value("type",Json{})},{"Count",value.value("array_size",Json{})},{"Location",value.value("location",Json{})},{"First value",value.value("first_element_values",Json{}).dump()}});
                Records("uniform-values",values);
            }
        }else section("Push constants",state.value("pushConstants",Json{}));
    }else ImGui::TextDisabled("No shader bound.");
    if(ImGui::CollapsingHeader("Capture details")){
        section("Dynamic commands",state.value("dynamic",Json{}));
        if(gles)section("Native GL state",glesState_);
        if(execution)for(const auto& note:execution->notes)ImGui::BulletText("%s",note.c_str());
        if(ImGui::TreeNodeEx("API call")){const auto record=Json::parse(arguments_,nullptr,false);if(!record.is_discarded())Properties("api",record);ImGui::TreePop();}
    }
    ImGui::EndChild();
    }
    ImGui::End();
}
} // namespace gfx
