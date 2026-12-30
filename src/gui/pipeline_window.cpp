#include "gui/workspace.h"
#include "gui/refresh_overlay.h"
#include "gui/inspection_widgets.h"
#include <algorithm>
#include <tuple>

namespace gfx {
namespace {
using inspection::Properties;
using inspection::Records;

uint64_t Number(const Json& value, const char* key) {
    const auto it = value.find(key);
    return it != value.end() && it->is_number() ? it->get<uint64_t>() : 0;
}

// D3D12 readback identifies graphics vs compute root bindings, not individual
// graphics shader visibility. Use the pipeline domain, and label it as such.
std::string RootBinding(const Json& metadata) {
    if (!metadata.contains("root_parameter")) return "-";
    auto label = "Root " + std::to_string(Number(metadata, "root_parameter"));
    if (metadata.contains("descriptor_range")) label += " / range " + std::to_string(Number(metadata, "descriptor_range"));
    if (metadata.contains("descriptor_index")) label += " [" + std::to_string(Number(metadata, "descriptor_index")) + "]";
    return label;
}

Json Fields(const Json& source, std::initializer_list<const char*> keys) {
    Json fields = Json::object();
    for (const auto* key : keys) {
        const auto it = source.find(key);
        if (it != source.end()) fields[key] = *it;
    }
    return fields;
}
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
    if(!capture_||selectedEvent_>=capture_->events.size()){ImGui::TextDisabled("Select an event to inspect its pipeline.");ImGui::End();return;}
    const bool d3d12=capture_->IsD3D12(), gles=capture_->IsGlTrace();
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
    const auto& event=capture_->events[selectedEvent_];
    const auto* selected=selectedExecution_>=0?&capture_->executions.at(selectedExecution_):nullptr;
    const auto* d3d12State=d3d12&&selected?selected->d3d12State.get():nullptr;
    const auto boundPipeline=d3d12State?Number(*d3d12State,"pipeline"):event.pipeline;
    uint64_t pipeline=inspectedPipeline_?inspectedPipeline_:boundPipeline;
    const bool separate=gles&&glesState_.at("program").value("binding_kind",std::string{})=="program_pipeline";
    if(separate)pipeline=glesState_.at("program").value("trace_pipeline",uint64_t{0});
    else if(capture_->IsDesktopGl())pipeline=glesState_.at("program").value("trace_program",uint64_t{0});
    const auto* execution=(gles||pipeline==boundPipeline)?selected:nullptr;
    ImGui::SetNextItemWidth(std::min(240.0f,ImGui::GetContentRegionAvail().x));
    const auto label=pipeline?(separate?"Program pipeline ":gles?"Program ":"Pipeline ")+std::to_string(pipeline):
        gles?"No program bound":"No pipeline bound";
    if(ImGui::BeginCombo("##pipeline",label.c_str())){
        std::vector<uint64_t> ids;
        if(separate)ids.push_back(pipeline);
        else if(d3d12)for(const auto& item:capture_->pipelineInfo)ids.push_back(item.first);
        else for(const auto& item:capture_->pipelines)ids.push_back(item.first);
        if(d3d12&&ImGui::Selectable("Selected execution",!inspectedPipeline_))inspectedPipeline_=0;
        ImGuiListClipper clip;clip.Begin(static_cast<int>(ids.size()));
        while(clip.Step())for(int i=clip.DisplayStart;i<clip.DisplayEnd;++i){const auto id=ids[i];const auto object=gles?capture_->objects.end():capture_->objects.find(id);
            const auto name=std::to_string(id)+(object!=capture_->objects.end()&&!object->second.name.empty()?"  "+object->second.name:"");
            if(ImGui::Selectable(name.c_str(),id==pipeline)&&id!=pipeline)JumpToPipeline(id);
        }ImGui::EndCombo();
    }
    if(gles||execution||!d3d12||!inspectedPipeline_){
        if(ImGui::GetContentRegionAvail().x>350.0f)ImGui::SameLine();
        if(gles)ImGui::TextDisabled("Call %llu",glesState_.at("call").get<uint64_t>());
        else if(execution)ImGui::TextDisabled("Block %llu | submit %llu",event.block,execution->submit);
        else ImGui::TextDisabled("Block %llu",event.block);
    }

    const auto found=capture_->pipelineInfo.find(pipeline);
    const Json empty=Json::object();
    const auto& recordedInfo=found!=capture_->pipelineInfo.end()&&found->second.is_object()?found->second:empty;
    const auto* recordedState=d3d12&&selected?(execution?d3d12State:nullptr):
        (pipeline==event.pipeline?event.state.get():nullptr);
    Json glInfo, glState;
    std::vector<ShaderStage> glStages;
    if(gles)BuildGlesPipelineView(glInfo,glState,glStages);
    const auto& info=gles?glInfo:recordedInfo;
    const auto& state=gles?glState:recordedState?*recordedState:empty;
    const auto stages=capture_->pipelines.find(pipeline);
    const auto* stageList=gles?&glStages:stages!=capture_->pipelines.end()?&stages->second:nullptr;
    const char* keys[]={"","VERTEX","TESSELLATION_CONTROL","TESSELLATION_EVALUATION","GEOMETRY","","FRAGMENT","","COMPUTE"};
    const char* dxKeys[]={"","VS","HS","DS","GS","","PS","","CS"};
    auto stageFor=[&](int index)->const ShaderStage*{
        if(!stageList||!*keys[index])return nullptr;
        for(const auto& stage:*stageList)
            if(d3d12?stage.stage==dxKeys[index]:stage.stage.find(keys[index])!=std::string::npos)return &stage;
        return nullptr;
    };
    const bool compute=stageFor(8)!=nullptr;
    const bool havePipeline=!d3d12||pipeline!=0;
    std::array<bool,9> activeStages{};
    for(int i=0;i<9;++i){
        const bool fixedFunction=i==0||i==5||i==7;
        activeStages[i]=fixedFunction?(havePipeline&&!compute):stageFor(i)!=nullptr;
    }
    const int previousStage=pipelineView_;
    if(compute)pipelineView_=8;
    else if(d3d12&&!activeStages[pipelineView_])pipelineView_=activeStages[6]?6:activeStages[1]?1:0;
    else if(!d3d12&&pipelineView_==8)pipelineView_=6;
    const bool changedStage=inspection::StageFlow(pipelineView_,activeStages,d3d12);
    if(changedStage||previousStage!=pipelineView_)ImGui::SetNextWindowScroll(ImVec2(0,0));
    ImGui::BeginChild("stage-details");
    const char* headings[]={"Vertex input","Vertex shader",d3d12?"Hull shader":"Tessellation control",d3d12?"Domain shader":"Tessellation evaluation","Geometry shader","Rasterizer",d3d12?"Pixel shader":"Fragment shader","Framebuffer / output merger","Compute shader"};
    ImGui::SeparatorText(headings[pipelineView_]);
    auto section=[&](const char* name,const Json& values,ImGuiTreeNodeFlags flags=ImGuiTreeNodeFlags_DefaultOpen){if(ImGui::CollapsingHeader(name,flags))Records(name,values);};
    auto bufferRows=[&](const char* heading,const std::vector<const ResourceArtifact*>& rows){
        if(!ImGui::CollapsingHeader(heading,ImGuiTreeNodeFlags_DefaultOpen))return;
        if(rows.empty()){ImGui::TextDisabled("None bound / no readable data");return;}
        const bool mesh=rows.front()->metadata.value("category","")=="mesh";
        auto ordered=rows;
        auto key=[&](const Json& m){return d3d12?
            std::make_tuple(Number(m,"root_parameter"),Number(m,"descriptor_range"),Number(m,"descriptor_index"),Number(m,"vertexBufferBinding")):
            std::make_tuple(Number(m,"set"),Number(m,"binding"),Number(m,"vertexBufferBinding"),Number(m,"arrayIndex"));};
        std::stable_sort(ordered.begin(),ordered.end(),[&](const auto* a,const auto* b){return key(a->metadata)<key(b->metadata);});
        if(ImGui::BeginTable(heading,5,ImGuiTableFlags_RowBg|ImGuiTableFlags_Resizable|ImGuiTableFlags_BordersInnerV)){
            for(auto* name:{gles?"Binding":d3d12?(mesh?"Input slot":"Root binding"):"Set / binding","Buffer","Offset","Bytes","Go"})ImGui::TableSetupColumn(name);ImGui::TableHeadersRow();
            int row=0;for(const auto* asset:ordered){const auto& m=asset->metadata;ImGui::PushID(row++);ImGui::TableNextRow();ImGui::TableNextColumn();
                if(gles)ImGui::TextUnformatted(info.value("bufferBindings",Json::object()).value(asset->file.u8string(),std::string("Unknown")).c_str());
                else if(mesh){if(d3d12&&asset->role=="indexBuffer")ImGui::TextUnformatted("Index");else ImGui::Text("%llu",Number(m,"vertexBufferBinding"));}
                else if(d3d12)ImGui::TextUnformatted(RootBinding(m).c_str());
                else ImGui::Text("%llu / %llu [%llu]",Number(m,"set"),Number(m,"binding"),Number(m,"arrayIndex"));
                ImGui::TableNextColumn();
                const auto id=Number(m,"bufferId");const auto object=gles?capture_->objects.end():capture_->objects.find(id);const auto name=object!=capture_->objects.end()&&!object->second.name.empty()?object->second.name:std::to_string(id);
                if(ImGui::Selectable(name.c_str()))OpenResource(*asset);if(gles)ImGui::SetItemTooltip("Replay buffer %llu; original trace object names remain separate",id);ImGui::TableNextColumn();ImGui::Text("%llu",Number(m,"offset"));ImGui::TableNextColumn();ImGui::Text("%llu",asset->size);ImGui::TableNextColumn();
                if(ImGui::SmallButton("View"))OpenResource(*asset);ImGui::PopID();
            }ImGui::EndTable();
        }
    };
    const bool current=execution&&dumpExecution_==selectedExecution_&&dumpBlock_==event.block;
    if(!havePipeline)ImGui::TextDisabled("Select an executed draw or dispatch, or choose a recorded pipeline.");
    else if(pipelineView_==0){
        ImGui::BeginDisabled(d3d12&&(!execution||event.name.rfind("Dispatch",0)==0));
        if(ImGui::Button("Mesh"))focusMesh_=true;
        ImGui::EndDisabled();
        const auto foundLayout=info.find(d3d12?"InputLayout":"pVertexInputState");
        const auto& layout=foundLayout!=info.end()&&foundLayout->is_object()?*foundLayout:empty;
        if(d3d12){
            auto attributes=Json::array();
            for(const auto& element:layout.value("pInputElementDescs",Json{}))if(element.is_object()){
                const auto name=element.find("SemanticName");
                const auto semantic=name!=element.end()&&name->is_string()?name->get<std::string>()+std::to_string(Number(element,"SemanticIndex")):std::string{};
                attributes.push_back({{"Attribute",semantic},{"Format",element.value("Format",Json{})},
                    {"Input slot",element.value("InputSlot",Json{})},{"Offset",element.value("AlignedByteOffset",Json{})},
                    {"Rate",element.value("InputSlotClass",Json{})},{"Step rate",element.value("InstanceDataStepRate",Json{})}});
            }
            section("Attributes",attributes);
        }else section("Attributes",layout.value("pVertexAttributeDescriptions",Json{}));
        section("Bindings",d3d12?state.value("vertex_buffers",Json{}):layout.value("pVertexBindingDescriptions",Json{}));
        std::vector<const ResourceArtifact*> vertex,index;
        if(current)for(const auto& asset:resources_)if(asset.file.extension()==".bin"&&asset.metadata.value("category","")=="mesh"){
            (asset.role=="indexBuffer"?index:vertex).push_back(&asset);
        }
        bufferRows("Vertex buffers",vertex);bufferRows("Index buffer",index);
        if(d3d12){
            auto assembly=Fields(info,{"PrimitiveTopologyType","IBStripCutValue"});
            assembly.update(Fields(state,{"topology","index_buffer"}));
            section("Input assembly",assembly);
        }else section("Input assembly",info.value("pInputAssemblyState",Json{}));
    }else if(pipelineView_==5){
        section("Rasterization",info.value(d3d12?"RasterizerState":"pRasterizationState",Json{}));
        section("Viewports",state.value("viewports",Json{}));section("Scissors",state.value("scissors",Json{}));
        section("Multisample",d3d12?Fields(info,{"SampleDesc","SampleMask"}):info.value("pMultisampleState",Json{}));
    }else if(pipelineView_==7){
        ImGui::SeparatorText("Render targets");
        if(current)DrawStageImages("",true);else ImGui::TextDisabled("Select a submitted draw for attachment readback.");
        if(d3d12){
            section("Attachment formats",Fields(info,{"NumRenderTargets","RTVFormats","DSVFormat"}));
            section("Attachment bindings",Fields(state,{"render_targets","depth_target"}));
        }
        section("Blend",info.value(d3d12?"BlendState":"pColorBlendState",Json{}));
        section("Depth / stencil",info.value(d3d12?"DepthStencilState":"pDepthStencilState",Json{}));
    }else if(const auto* stage=stageFor(pipelineView_)){
        if(d3d12)ImGui::Text("PSO %llu | %s",stage->module,stage->stage.c_str());
        else if(gles){const auto name=inspection::StageName(stage->stage);ImGui::Text("Program %llu | entry %s",info.at("stagePrograms").at(name).value("program",uint64_t{0}),stage->entry.c_str());}
        else ImGui::Text("Module %llu | entry %s",stage->module,stage->entry.c_str());
        ImGui::SameLine();
        if(ImGui::Button("View shader"))LoadShader(*stage);
        if(d3d12)ImGui::SetItemTooltip("Inspect captured shader bytecode (read-only)");
        const auto stageName=d3d12?(compute?"compute":"graphics"):pipelineView_==1?"vertex":pipelineView_==6?"fragment":pipelineView_==8?"compute":pipelineView_==2?"tessellationControl":pipelineView_==3?"tessellationEvaluation":"geometry";
        ImGui::SeparatorText("Resources");
        if(d3d12&&!compute)ImGui::TextWrapped("Graphics root bindings are shared here; per-stage visibility is not tracked.");
        if(current)DrawStageImages(stageName,false);else ImGui::TextDisabled("Select a submitted draw for resource readback.");
        std::vector<const ResourceArtifact*> uniform,storage;
        if(current)for(const auto& asset:resources_)if(asset.file.extension()==".bin"&&asset.metadata.value("category","")=="input"&&inspection::ReferencedBy(asset.metadata,stageName)){
            const auto type=asset.metadata.value("type",std::string{});
            if(d3d12&&!asset.metadata.contains("bufferId"))continue;
            const bool isStorage=d3d12?type.find("CBV")==std::string::npos:asset.role=="storageBuffer"||type.find("STORAGE")!=std::string::npos;
            (isStorage?storage:uniform).push_back(&asset);
        }
        bufferRows(d3d12?"Constant buffers":"Uniform buffers",uniform);
        bufferRows(d3d12?"Other buffers":"Storage buffers",storage);
        if(d3d12){
            const auto domain=std::string(stageName);
            auto root=Fields(state,{"descriptor_heaps"});
            for(const auto* suffix:{"_root_signature","_root_parameters"}){
                const auto key=domain+suffix;
                if(state.contains(key))root[key]=state.at(key);
            }
            section("Root signature and parameters",root,ImGuiTreeNodeFlags_None);
        }else{
            if(ImGui::CollapsingHeader("Samplers",ImGuiTreeNodeFlags_DefaultOpen))DrawStageSamplers(*stage,execution);
            if(gles){
                if(ImGui::CollapsingHeader("Uniform values")){Json values=Json::array();const auto& root=glesState_.value("effective_program",glesState_.at("program"));const Json* executable=&root;
                    if(root.contains("stage_programs")&&root.at("stage_programs").contains(stageName))executable=&root.at("executables").at(root.at("stage_programs").at(stageName).get<std::string>());
                    for(const auto& value:executable->value("uniforms",Json::array()))if(inspection::ReferencedBy(value,stageName))values.push_back({{"Name",value.value("name",Json{})},{"Type",value.value("type",Json{})},{"Count",value.value("array_size",Json{})},{"Location",value.value("location",Json{})},{"First value",value.value("first_element_values",Json{}).dump()}});
                    Records("uniform-values",values);
                }
            }else section("Push constants",state.value("pushConstants",Json{}));
        }
    }else ImGui::TextDisabled("No shader bound.");
    if(ImGui::CollapsingHeader("Capture details")){
        if(d3d12){
            section("Recorded PSO",info,ImGuiTreeNodeFlags_None);
            if(execution)section("Selected execution bindings",state,ImGuiTreeNodeFlags_None);
        }else section("Dynamic commands",state.value("dynamic",Json{}));
        if(gles)section("Native GL state",glesState_);
        if(execution)for(const auto& note:execution->notes)ImGui::BulletText("%s",note.c_str());
        if(ImGui::TreeNodeEx("API call")){const auto record=Json::parse(arguments_,nullptr,false);if(!record.is_discarded())Properties("api",record);ImGui::TreePop();}
    }
    ImGui::EndChild();
    }
    ImGui::End();
}
} // namespace gfx
