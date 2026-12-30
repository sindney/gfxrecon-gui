#include "gui/workspace.h"
#include "gui/icons.h"
#include "gui/inspection_widgets.h"
#include "analysis/image_details.h"
#include "analysis/image_subresources.h"
#include <misc/cpp/imgui_stdlib.h>
#include <tuple>
#include "gui/refresh_overlay.h"
#include "core/image_decode.h"
#include <algorithm>

namespace gfx {
namespace {
bool IsViewableImage(const ResourceArtifact& a){return a.file.extension()==".bmp"||a.file.extension()==".png"||IsAstcArtifact(a.file,a.metadata);}
uint64_t Number(const Json& m,const char* key){const auto it=m.find(key);return it!=m.end()&&it->is_number()?it->get<uint64_t>():0;}
std::string ImageBinding(const ResourceArtifact& asset){const auto& m=asset.metadata;
    const auto api=m.value("api",std::string{});
    if((api=="gles"||api=="opengl")&&m.value("category",std::string{})=="input"){
        auto label=m.value("stage",std::string("shader"))+" unit "+std::to_string(Number(m,"binding"))+" | "+m.value("uniform",std::string{});
        if(api=="opengl"&&m.contains("cubeFace"))label+=" | face "+std::to_string(Number(m,"cubeFace"));
        return label;
    }
    if(api=="d3d12" && m.value("category","")=="input"){
        auto label=m.value("stage",std::string("shader"))+" root "+std::to_string(Number(m,"root_parameter"));
        if(m.contains("descriptor_range"))label+=" range "+std::to_string(Number(m,"descriptor_range"));
        if(m.contains("descriptor_index"))label+=" ["+std::to_string(Number(m,"descriptor_index"))+"]";
        return label;
    }
    if(m.value("category","")=="input")return m.value("stage",std::string("shader"))+" s"+std::to_string(Number(m,"set"))+" b"+std::to_string(Number(m,"binding"))+"["+std::to_string(Number(m,"arrayIndex"))+"]";
    return m.value("aspect",std::string("Output"))+" "+std::to_string(Number(m,"location"));
}
std::string ImageName(const ResourceArtifact& asset){return std::string(asset.metadata.value("category",std::string{})=="input"?"Texture ":"Image ")+std::to_string(Number(asset.metadata,"imageId"))+" | "+asset.metadata.value("format",std::string("decoded RGB"));}
}

void Workspace::DrawBoundImages(const char* id,bool compact){
    if(!capture_||selectedExecution_<0){ImGui::TextWrapped("Select a submitted draw.");return;}
    if(dumpExecution_!=selectedExecution_||dumpBlock_!=capture_->events[selectedEvent_].block){
        ImGui::TextWrapped("%s",ExecutionState(selectedExecution_)==PanelState::Running?"Fetching bound textures and render targets...":"No image readback for this selection.");return;
    }
    ImGui::PushID(id);
    for(const auto& category:{std::string("output"),std::string("input")}){
        ImGui::SeparatorText(category=="output"?"Render targets":"Textures");
        std::vector<const ResourceArtifact*> images;
        for(const auto* image:ImageBindingRepresentatives(resources_))if(IsViewableImage(*image)&&image->metadata.value("category","")==category)images.push_back(image);
        auto number=[](const Json& object,const char* key){const auto value=object.find(key);return value!=object.end()&&value->is_number()?value->get<uint64_t>():0;};
        std::stable_sort(images.begin(),images.end(),[&](const auto* a,const auto* b){return std::make_tuple(a->metadata.value("stage",std::string{}),number(a->metadata,"set"),number(a->metadata,"binding"),number(a->metadata,"arrayIndex"),number(a->metadata,"location"),a->metadata.value("aspect",std::string{}))<std::make_tuple(b->metadata.value("stage",std::string{}),number(b->metadata,"set"),number(b->metadata,"binding"),number(b->metadata,"arrayIndex"),number(b->metadata,"location"),b->metadata.value("aspect",std::string{}));});
        if(images.empty()){ImGui::TextDisabled("None readable");continue;}
        if(ImGui::BeginTable(category.c_str(),compact?2:4,ImGuiTableFlags_RowBg|ImGuiTableFlags_Resizable|ImGuiTableFlags_BordersInnerV)){
            ImGui::TableSetupColumn("Binding");ImGui::TableSetupColumn("Image");if(!compact){ImGui::TableSetupColumn("Format");ImGui::TableSetupColumn("Size");}ImGui::TableHeadersRow();
            size_t row=0;for(const auto* image:images){const auto& m=image->metadata;
                const auto binding=ImageBinding(*image);
                ImGui::PushID(static_cast<int>(row++));ImGui::TableNextRow();ImGui::TableNextColumn();
                ImGui::BeginDisabled(Busy()&&!autoReplayRunning_);
                if(ImGui::Selectable(binding.c_str(),selectedDrawImage_==image->file&&resourceMetadata_==m))OpenResource(*image);
                ImGui::EndDisabled();ImGui::SetItemTooltip("Open image %llu in Image\n%s",number(m,"imageId"),image->file.filename().u8string().c_str());
                ImGui::TableNextColumn();const auto object=capture_->IsGlTrace()?capture_->objects.end():capture_->objects.find(number(m,"imageId"));
                const auto name=object!=capture_->objects.end()&&!object->second.name.empty()?object->second.name:std::to_string(number(m,"imageId"));if(ImGui::Selectable(name.c_str(),selectedDrawImage_==image->file&&resourceMetadata_==m))OpenResource(*image);
                if(!compact){ImGui::TableNextColumn();ImGui::TextUnformatted(m.value("format",std::string{}).c_str());ImGui::TableNextColumn();ImGui::TextUnformatted(m.value("dimensions",m.value("extent",Json())).dump().c_str());}
                ImGui::PopID();
            }ImGui::EndTable();
        }
    }ImGui::PopID();
}
void Workspace::InvalidateDrawResources(){
    glesState_=Json::object();
    glesOriginalState_=Json::object();glesDiagnosticImages_.clear();glesDiagnosticReports_.clear();glesDiagnosticScope_.clear();glesDisplayedMode_=0;
    inspectionCache_.clear();inspectionCacheBytes_=0;displayedInspectionKey_.clear();
    resources_.clear();dumpExecution_=-1;dumpBlock_=0;drawHasInputs_=false;
    executionStatuses_.clear();
    ResetImageDocuments();resourceMode_=0;imageShownGeneration_=0;
    diagnosticResources_.clear();diagnosticErrors_.clear();diagnosticExecution_=-1;uvDetail_.clear();pendingImageSelection_.reset();
}
void Workspace::DrawStageImages(const std::string& stage,bool outputs){
    const bool d3d12=capture_->IsD3D12();
    std::vector<const ResourceArtifact*> images;
    for(const auto* asset:ImageBindingRepresentatives(resources_))if((d3d12||IsViewableImage(*asset))&&asset->metadata.value("category","")== (outputs?"output":"input")&&(outputs||inspection::ReferencedBy(asset->metadata,stage)))images.push_back(asset);
    std::stable_sort(images.begin(),images.end(),[&](const auto* a,const auto* b){
        auto key=[&](const Json& m){return d3d12?
            std::make_tuple(Number(m,"root_parameter"),Number(m,"descriptor_range"),Number(m,"descriptor_index"),Number(m,"location")):
            std::make_tuple(Number(m,"set"),Number(m,"binding"),Number(m,"arrayIndex"),Number(m,"location"));};
        return key(a->metadata)<key(b->metadata);
    });
    if(images.empty()){ImGui::TextDisabled("None bound / no readable images");return;}
    if(ImGui::BeginTable("stage-images",5,ImGuiTableFlags_RowBg|ImGuiTableFlags_Resizable|ImGuiTableFlags_BordersInnerV)){
        for(const auto* name:{"Binding","Type","Resource","Contents","Format"})ImGui::TableSetupColumn(name);ImGui::TableHeadersRow();
        int row=0;for(const auto* asset:images){const auto& m=asset->metadata;ImGui::PushID(row++);ImGui::TableNextRow();ImGui::TableNextColumn();
            if(ImGui::Selectable(ImageBinding(*asset).c_str()))OpenResource(*asset);
            ImGui::TableNextColumn();const auto type=d3d12&&!outputs?m.value("type",std::string{}):std::string{};
            ImGui::TextUnformatted(type.find("UAV")!=std::string::npos?"Read/write image":outputs?"Attachment":"Texture");
            ImGui::TableNextColumn();
            const auto id=Number(m,"imageId");const auto found=capture_->IsGlTrace()?capture_->objects.end():capture_->objects.find(id);const auto name=found!=capture_->objects.end()&&!found->second.name.empty()?found->second.name:"Image "+std::to_string(id);
            if(ImGui::Selectable(name.c_str()))OpenResource(*asset);
            ImGui::SetItemTooltip("%s",ImageDetails(m).c_str());ImGui::TableNextColumn();
            const auto dimensions=m.value("dimensions",m.value("extent",Json::array()));
            if(dimensions.is_array()&&dimensions.size()>=2)ImGui::Text("%s x %s",dimensions[0].dump().c_str(),dimensions[1].dump().c_str());
            ImGui::TableNextColumn();const auto format=m.value("format",std::string{});ImGui::TextUnformatted(format.c_str());
            const auto reason=m.value("display_reason",std::string{});
            if(reason.empty())ImGui::SetItemTooltip("%s",format.c_str());
            else ImGui::SetItemTooltip("%s\n%s (opens raw bytes)",format.c_str(),reason.c_str());
            ImGui::PopID();
        }ImGui::EndTable();
    }
}
void Workspace::DrawStageSamplers(const ShaderStage& stage,const Execution* execution){
    if(!execution){ImGui::TextDisabled("No submitted bindings");return;}
    struct Row{std::string binding,label,filter,address;Json details;bool immutable=false;};std::vector<Row> rows;
    const bool gles=capture_->IsGlTrace();
    if(gles){
        for(const auto& texture:glesState_.value("textures",Json::array()))if(inspection::ReferencedBy(texture,inspection::StageName(stage.stage))){
            const auto sampler=texture.value("replay_sampler",uint64_t{0});
            rows.push_back({"unit "+std::to_string(texture.value("unit",uint64_t{0})),sampler?"Sampler "+std::to_string(sampler):"Texture parameters",inspection::Value(texture.value("mag_filter",Json{})),inspection::Value(texture.value("wrap_s",Json{})),texture});
        }
    }else for(const auto& slot:CollectStageSamplers(*capture_,*execution,stage)){
        const auto object=capture_->objects.find(slot.sampler);const auto info=object!=capture_->objects.end()?object->second.createInfo:Json::object();
        rows.push_back({std::to_string(slot.set)+" / "+std::to_string(slot.binding)+" ["+std::to_string(slot.arrayIndex)+"]","Sampler "+std::to_string(slot.sampler),inspection::Value(info.value("magFilter",Json{})),inspection::Value(info.value("addressModeU",Json{})),info,slot.immutable});
    }
    if(rows.empty()){ImGui::TextDisabled("No recorded sampler bindings for this stage.");return;}
    if(ImGui::BeginTable("stage-samplers",4,ImGuiTableFlags_RowBg|ImGuiTableFlags_Resizable|ImGuiTableFlags_BordersInnerV)){
        for(const auto* title:{gles?"Binding":"Set / binding","Sampler","Filter","Address mode"})ImGui::TableSetupColumn(title);ImGui::TableHeadersRow();
        int index=0;for(const auto& row:rows){
            ImGui::PushID(index++);ImGui::TableNextRow();ImGui::TableNextColumn();ImGui::TextUnformatted(row.binding.c_str());ImGui::TableNextColumn();
            if(ImGui::Selectable(row.label.c_str())){objectDetails_=row.details;objectLabel_=row.label;resourceTab_=5;resourceTabRequest_=true;focusResources_=true;}
            ImGui::SetItemTooltip("%s%s",row.immutable?"Immutable sampler\n":"",row.details.dump(2).c_str());ImGui::TableNextColumn();ImGui::TextUnformatted(row.filter.c_str());ImGui::TableNextColumn();ImGui::TextUnformatted(row.address.c_str());ImGui::PopID();
        }ImGui::EndTable();
    }
}
void Workspace::ResetImageDocuments(){
    InvalidateImageView();
    for(auto& [path,thumbnail]:assetThumbnails_)thumbnail.Release();
    assetThumbnails_.clear();failedThumbnails_.clear();imageTabs_.clear();imageTab_=-1;imageTabRequest_=false;
    resourceImage_.Release();selectedDrawImage_.clear();
}
void Workspace::DrawImages(){
    // A focus request is kept until the window is really shown, and is issued before Begin() so it
    // applies to Image itself: Begin() clears its own pending flags, so a SetNextWindowFocus() placed
    // after it is consumed by whichever window begins next in the frame, which pulls that window's
    // tab forward and hides Image. When Image is docked behind another tab, Begin() returns early
    // and the request is lost, leaving a live session on a tab that never shows the device stream.
    // FocusWindow() does not select a docked tab in this ImGui version, so the dock node's selected
    // tab is set directly instead.
    if(focusImage_)ImGui::SetNextWindowFocus();
    if(!ImGui::Begin("Image")){
        if(focusImage_){
            if(auto* node=ImGui::GetWindowDockNode();node&&node->TabBar){
                node->TabBar->SelectedTabId=node->TabBar->NextSelectedTabId=ImGui::GetCurrentWindow()->TabId;
                focusImage_=false;
            }
        }
        ImGui::End();return;
    }
    // Shown: the request has been honoured, and Image's tab is already the selected one.
    focusImage_=false;
    if (inspection_) { DrawGlesLiveImage(); ImGui::End(); return; }
    // Resource loads allocate GL textures and must run on the GUI context,
    // including cached mode switches requested by automation.
    if(!Busy()&&!pendingDraw_)RestoreImageSelection();
    {
    RefreshOverlay refresh(Refreshing("Image"));
    const std::function<void()> drawVisualizationToolbar = [this]{
        if (capture_ && capture_->IsD3D12()) {
            ImGui::TextDisabled("D3D12 visualization modes unavailable");
            return;
        }
        const bool drawSelected=capture_&&selectedExecution_>=0&&selectedEvent_<capture_->events.size()&&capture_->events[selectedEvent_].name.rfind("vkCmdDraw",0)==0;
        const float selectorWidth = ImGui::GetFontSize()*5;
        const bool glDrawSelected=capture_&&capture_->IsGlTrace()&&selectedExecution_>=0&&selectedEvent_<capture_->events.size()&&capture_->events[selectedEvent_].name.find("Draw")!=std::string::npos;
        ImGui::BeginDisabled(!drawSelected&&!glDrawSelected);
        int mode=drawVisualization_; ImGui::SetNextItemWidth(selectorWidth);
        if(glDrawSelected){
            const char* labels[]{"Original","Solid coverage","Wireframe","Depth pass & fail","UV density","Orange outline"};const auto capability=glesState_.value("diagnostic_capabilities",Json::object());const auto modes=capability.value("modes",Json::array());
            if(ImGui::BeginCombo("##draw-visualization",labels[std::clamp(mode,0,5)])){
                for(int candidate=0;candidate<6;++candidate){const bool available=candidate==0||std::find(modes.begin(),modes.end(),Json(candidate))!=modes.end();ImGui::BeginDisabled(!available);
                    if(ImGui::Selectable(labels[candidate],candidate==mode))SetDrawVisualization(candidate,selectedSubdraw_);ImGui::EndDisabled();
                    if(!available&&ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip|ImGuiHoveredFlags_AllowWhenDisabled))ImGui::SetTooltip("%s",(candidate==4?capability.value("uv_unavailable",capability.value("unavailable",std::string("Replay the draw to read supported diagnostics"))):capability.value("unavailable",std::string("Replay the draw with the Inspector diagnostic retracer"))).c_str());
                }ImGui::EndCombo();
            }
        }else if(ImGui::Combo("##draw-visualization",&mode,"Original\0Solid coverage\0Wireframe\0Depth pass & fail\0UV density\0Orange outline\0"))SetDrawVisualization(mode,selectedSubdraw_);
        ImGui::SetItemTooltip("Solid/wireframe: geometry without depth occlusion.\nDepth: green passes, red fails against depth before the selected draw/batch.\nFragment discard, stencil and shader depth writes are not emulated.");
        if(glDrawSelected&&drawVisualization_==4&&glesState_.contains("diagnostic")&&glesState_.at("diagnostic").contains("uv_basis")){
            const auto& basis=glesState_.at("diagnostic").at("uv_basis");ImGui::SetItemTooltip("UV basis: %s\nReference: %s | texture unit %d | extent %s\n%s",basis.value("varying",std::string{}).c_str(),basis.value("texture_uniform",std::string{}).c_str(),basis.value("texture_unit",-1),basis.value("texel_extent",Json::array()).dump().c_str(),basis.value("metric",std::string{}).c_str());
        }
        ImGui::EndDisabled();
        const auto args=drawSelected?capture_->ReadEvent(selectedEvent_).value("function",Json::object()).value("args",Json::object()):Json::object();
        const bool gles=capture_&&capture_->IsGles()&&selectedExecution_>=0&&dumpExecution_==selectedExecution_;
        const auto commands=gles?glesState_.value("subdraws",Json::object()):Json::object();
        const auto count=gles?commands.value("count",0u):args.value("drawCount",0u);
        const bool indirect=gles?commands.value("known",false)&&count>1:drawSelected&&capture_->events[selectedEvent_].name.find("Indirect")!=std::string::npos&&count;
        ImGui::SameLine(); ImGui::BeginDisabled(!indirect);
        ImGui::SetNextItemWidth(selectorWidth);
        const auto label=!indirect?"All draws":selectedSubdraw_<0?"All "+std::to_string(count)+" draws":"Draw "+std::to_string(selectedSubdraw_)+" / "+std::to_string(count);
            if(ImGui::BeginCombo("##indirect-subdraw",label.c_str())){
                if(ImGui::Selectable(("All "+std::to_string(count)+" draws").c_str(),selectedSubdraw_<0))SetDrawVisualization(drawVisualization_,-1);
                ImGuiListClipper clipper;clipper.Begin(static_cast<int>(std::min(count,65536u)));
                while(clipper.Step())for(int index=clipper.DisplayStart;index<clipper.DisplayEnd;++index){const auto i=static_cast<uint32_t>(index);std::string name="Draw "+std::to_string(i);
                    if(indirectParameters_.contains("indirectParams")&&i<indirectParameters_["indirectParams"].size()){const auto& p=indirectParameters_["indirectParams"][i];name+=" | "+p.value("indexCount",p.value("vertexCount",Json())).dump()+" vertices/indices, "+p.value("instanceCount",Json()).dump()+" instances";}
                    if(gles&&commands.contains("parameters")&&i<commands["parameters"].size()){const auto& p=commands["parameters"][i].at("parameters");name+=" | "+p.value("count",Json{}).dump()+" vertices/indices, "+p.value("instancecount",Json(1)).dump()+" instances";}
                    name+="###subdraw-"+std::to_string(i);
                    if(ImGui::Selectable(name.c_str(),selectedSubdraw_==int(i)))SetDrawVisualization(drawVisualization_,int(i));
                }ImGui::EndCombo();
            }
        ImGui::EndDisabled();
        if(ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip|ImGuiHoveredFlags_AllowWhenDisabled)){
            if(gles&&count==1)ImGui::SetTooltip("This native call contains one draw. Instances are not separate subdraws.");
            else if(gles&&!commands.value("known",false))ImGui::SetTooltip("%s",commands.value("unavailable",std::string("Replay this native call to read its actual command count.")).c_str());
            else ImGui::SetTooltip("Choose an actual subdraw. Earlier subdraws replay normally, the chosen command is included, and later commands are omitted. All draws restores the aggregate event.");
        }
        {
            const bool selected=resourceMode_!=2&&imageTab_>=0&&imageTab_<int(imageTabs_.size());
            const auto metadata=selected?imageTabs_[imageTab_].metadata:Json::object();
            const auto mip=Number(metadata,"mipLevel"),count=Number(metadata,"mipLevels");const auto preview="Mip "+std::to_string(mip);
            const bool input=metadata.value("category","")=="input";
            const auto allocatedLevels=metadata.value("allocatedMipLevels",Json::array());
            const bool multiple=metadata.value("api",std::string{})=="gles"?allocatedLevels.size()>1:count>1;
            const bool alternatives=multiple&&(input||std::any_of(resources_.begin(),resources_.end(),[&](const auto& candidate){return ImageBindingKey(candidate.metadata)==ImageBindingKey(metadata)&&Number(candidate.metadata,"mipLevel")!=mip;}));
            ImGui::SameLine();ImGui::BeginDisabled(Busy()||!selected||!alternatives);ImGui::SetNextItemWidth(selectorWidth);
            if(ImGui::BeginCombo("##image-mip",preview.c_str())){
                for(uint32_t level=0;level<std::min<uint64_t>(count,32);++level){
                    const auto allocated=metadata.value("allocatedMipLevels",Json::array());if(metadata.value("api",std::string{})=="gles"&&std::find(allocated.begin(),allocated.end(),Json(level))==allocated.end())continue;
                    const bool available=input||std::any_of(resources_.begin(),resources_.end(),[&](const auto& candidate){return ImageBindingKey(candidate.metadata)==ImageBindingKey(metadata)&&Number(candidate.metadata,"mipLevel")==level;});
                    ImGui::BeginDisabled(!available);
                    if(ImGui::Selectable(("Mip "+std::to_string(level)).c_str(),mip==level))SelectImageMip(level);
                    ImGui::EndDisabled();
                }ImGui::EndCombo();
            }ImGui::EndDisabled();
            if(ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip|ImGuiHoveredFlags_AllowWhenDisabled)){
                const auto sourceCount=metadata.value("sourceMipCount",count);
                const auto help=!selected?std::string("Mip selection applies to image resources; this view has no selectable mip levels."):
                    metadata.value("api",std::string{})=="gles"?std::to_string(sourceCount)+" allocated source mip level(s); this artifact contains level "+std::to_string(mip)+".\nInput subresources are read from the device on demand.":
                    count?std::to_string(count)+(count==1?" mip level. No other level to select.":" mip levels. Level numbers start at zero.\nInput levels are read on demand; outputs expose levels present in their readback."):
                    std::string("The image's mip count is unavailable.");
                ImGui::SetTooltip("%s\nThis is the preview level, not the shader's per-pixel LOD.",help.c_str());
            }
            if(metadata.value("api",std::string{})=="gles"){
                const auto axis=[&](const char* label,const char* field,uint64_t count){
                    if(count<=1)return;const auto current=Number(metadata,field);const auto preview=std::string(label)+" "+std::to_string(current);
                    ImGui::SameLine();ImGui::BeginDisabled(Busy()||!input);ImGui::SetNextItemWidth(selectorWidth);
                    if(ImGui::BeginCombo((std::string("##image-")+field).c_str(),preview.c_str())){
                        ImGuiListClipper clip;clip.Begin(int(std::min<uint64_t>(count,65536)));while(clip.Step())for(int index=clip.DisplayStart;index<clip.DisplayEnd;++index){
                            if(ImGui::Selectable((std::string(label)+" "+std::to_string(index)).c_str(),current==uint64_t(index)))
                                SelectGlesImageView(uint32_t(mip),field==std::string("arrayLayer")?index:uint32_t(Number(metadata,"arrayLayer")),field==std::string("cubeFace")?index:uint32_t(Number(metadata,"cubeFace")),field==std::string("depth")?index:uint32_t(Number(metadata,"depth")));
                        }ImGui::EndCombo();
                    }ImGui::EndDisabled();if(!input)ImGui::SetItemTooltip("Only the bound attachment subresource is exported for this draw.");
                };
                axis("Layer","arrayLayer",Number(metadata,"arrayLayers"));axis("Face","cubeFace",Number(metadata,"cubeFaces"));axis("Slice","depth",Number(metadata,"sliceCount"));
            }
        }
    };
    const bool matches=capture_&&selectedExecution_>=0&&dumpExecution_==selectedExecution_&&dumpBlock_==capture_->events[selectedEvent_].block;
    if(matches&&imageShownGeneration_==selectionGeneration_&&diagnosticExecution_==selectedExecution_){
        const auto error=diagnosticErrors_.find(drawVisualization_);
        if(error!=diagnosticErrors_.end()){
            ReportProblem("Draw visualization unavailable",error->second+"\n\nThe original image is retained.");
            drawVisualization_=0;
        }
    }
    if(resourceMode_==2){
        if(drawVisualizationToolbar) drawVisualizationToolbar();
        if(ImGui::Button("Back to images"))resourceMode_=0;
        DrawBuffer();
    }else{
        // Every selection initially opens color, independently of the previously viewed input slot.
        if(matches&&imageView_!=0&&imageTabs_.empty()&&!Refreshing("Image")){
            const ResourceArtifact* initial=nullptr;
            for(const auto& asset:resources_)if(IsViewableImage(asset)&&asset.metadata.value("category","")=="output"){
                if(!initial)initial=&asset;
                if(asset.metadata.value("aspect","")=="COLOR"){initial=&asset;break;}
            }
            if(initial)OpenResource(*initial,0,false);
        }
        const float available=ImGui::GetContentRegionAvail().x;
        // The side panel width is the user's choice, dragged at the splitter; 0 means the default.
        // The same splitter the live Image panel uses, so both modes behave alike.
        const float grip=icons::SplitterWidth();
        const float sidebar=std::clamp(imageSidebarWidth_>0?imageSidebarWidth_:std::clamp(available*.23f,170.0f,280.0f),170.0f,std::max(170.0f,available-170.0f-grip));
        ImGui::BeginChild("image-document",ImVec2(std::max(120.0f,available-sidebar-grip),0),ImGuiChildFlags_None,ImGuiWindowFlags_HorizontalScrollbar);
        if(ImGui::BeginTabBar("image-documents",ImGuiTabBarFlags_FittingPolicyScroll|ImGuiTabBarFlags_AutoSelectNewTabs)){
            const bool glDraw=capture_&&capture_->IsGlTrace()&&displayedDraw_>=0;
            const char* presentation=glDraw
                ? (displayedDepthPreview_ ? "Selected draw depth###Frame presentation" : "Selected draw output###Frame presentation")
                : "Frame presentation";
            if(ImGui::BeginTabItem(presentation,nullptr,imageTabRequest_&&imageTab_<0?ImGuiTabItemFlags_SetSelected:0)){
                if(!imageTabRequest_||imageTab_<0){if(imageTab_>=0)InvalidateImageView();imageTab_=-1;imageView_=0;resourceMode_=0;}
                ImGui::EndTabItem();
            }
            if(glDraw)ImGui::SetItemTooltip("%s",lastReplayTarget_.c_str());
            for(size_t i=0;i<imageTabs_.size();){
                const auto label=ImageBinding(imageTabs_[i])+"###asset-tab-"+std::to_string(i);bool open=true;
                if(ImGui::BeginTabItem(label.c_str(),&open,imageTabRequest_&&imageTab_==int(i)?ImGuiTabItemFlags_SetSelected:0)){
                    if((!imageTabRequest_||imageTab_==int(i))&&(imageTab_!=int(i)||!resourceImage_.Width()))OpenResource(imageTabs_[i]);
                    ImGui::EndTabItem();
                }
                if(!open){InvalidateImageView();imageTabs_.erase(imageTabs_.begin()+i);if(imageTab_>=int(i)){imageTab_=-1;imageView_=0;resourceMode_=0;imageTabRequest_=true;}continue;}++i;
            }
            ImGui::EndTabBar();imageTabRequest_=false;
        }
        if(imageTab_>=0&&imageTab_<int(imageTabs_.size())){
            const auto& asset=imageTabs_[imageTab_];
            const auto target=Number(asset.metadata,"textureTarget");
            const auto address=target==0x8513?" | face "+std::to_string(Number(asset.metadata,"cubeFace")):target==0x806f?" | slice "+std::to_string(Number(asset.metadata,"depth")):" | layer "+std::to_string(Number(asset.metadata,"arrayLayer"));
            const auto details=ImageName(asset)+" | mip "+std::to_string(Number(asset.metadata,"mipLevel"))+address;
            resourceImage_.Draw(details,ImageDetails(asset.metadata),drawVisualizationToolbar);
        }else if(hasComparison_){
            ImGui::Combo("Compare",&comparisonMode_,"Side by side\0Absolute difference\0");
            if(comparisonMode_==1)differenceImage_.Draw({}, {}, drawVisualizationToolbar);
            else{ImGui::Columns(2,"comparison",true);ImGui::PushID("baseline");image_.Draw({}, {}, drawVisualizationToolbar);ImGui::PopID();ImGui::NextColumn();ImGui::PushID("modified");modifiedImage_.Draw({}, {}, drawVisualizationToolbar);ImGui::PopID();ImGui::Columns(1);}
        }else image_.Draw({}, {}, drawVisualizationToolbar);
        ImGui::EndChild();ImGui::SameLine();
        imageSidebarWidth_=icons::Splitter("##image-sidebar-splitter",ImGui::GetContentRegionAvail().y,sidebar,170.0f,std::max(170.0f,available-170.0f-grip));
        ImGui::SameLine();
        ImGui::BeginChild("image-bindings",ImVec2(0,0));
        const int sidebarSelection=imageSidebar_;
        if(ImGui::BeginTabBar("image-binding-tabs")){
            if(ImGui::BeginTabItem("Inputs",nullptr,ImGui::IsWindowAppearing()&&sidebarSelection==0?ImGuiTabItemFlags_SetSelected:0)){imageSidebar_=0;ImGui::EndTabItem();}
            if(ImGui::BeginTabItem("Outputs",nullptr,ImGui::IsWindowAppearing()&&sidebarSelection==1?ImGuiTabItemFlags_SetSelected:0)){imageSidebar_=1;ImGui::EndTabItem();}
            ImGui::EndTabBar();
        }
        ImGui::BeginChild("asset-list");
        if(!imageSidebar_&&capture_&&selectedExecution_>=0&&capture_->events[selectedEvent_].name.rfind("vkCmdDispatch",0)==0)
            ReportProblem("Image inspection unavailable","Image input inspection is not supported for compute dispatches yet.","compute-inputs");
        else if(!matches&&!Refreshing("Image"))ImGui::TextDisabled("No image readback for this selection.");
        else{
            int row=0;bool decoded=false,any=false;
            std::vector<const ResourceArtifact*> assets;
            for(const auto* asset:ImageBindingRepresentatives(resources_))if(IsViewableImage(*asset)&&asset->metadata.value("category","")== (imageSidebar_?"output":"input"))assets.push_back(asset);
            std::stable_sort(assets.begin(),assets.end(),[](const auto* a,const auto* b){return std::make_tuple(a->metadata.value("stage",std::string{}),Number(a->metadata,"set"),Number(a->metadata,"binding"),Number(a->metadata,"arrayIndex"),Number(a->metadata,"location"),a->metadata.value("aspect",std::string{}))<std::make_tuple(b->metadata.value("stage",std::string{}),Number(b->metadata,"set"),Number(b->metadata,"binding"),Number(b->metadata,"arrayIndex"),Number(b->metadata,"location"),b->metadata.value("aspect",std::string{}));});
            for(const auto* item:assets){const auto& asset=*item;
                any=true;ImGui::PushID(row++);auto& thumbnail=assetThumbnails_[asset.file];
                // Bound thumbnail storage and decode one visible preview per UI frame.
                if(ImGui::IsRectVisible(ImVec2(100,112))&&!decoded&&!thumbnail.Width()&&!failedThumbnails_.count(asset.file)&&assetThumbnails_.size()<=128){
                    try{
                        const auto aspect=asset.metadata.value("aspect",std::string{});
                        const auto format=ImageDisplayFormat(asset.metadata);
                        if(asset.file.extension()==".png")thumbnail.LoadThumbnailPng(asset.file,aspect,format);
                        else thumbnail.LoadThumbnailBmp(asset.file,aspect,format);
                    }catch(...){failedThumbnails_.insert(asset.file);}decoded=true;
                }
                const auto label=ImageBinding(asset);
                const bool selected=imageTab_>=0&&resourceMetadata_.is_object()&&ImageBindingKey(resourceMetadata_)==ImageBindingKey(asset.metadata);
                if(thumbnail.DrawPreview((label+"##asset").c_str(),ImVec2(std::max(100.0f,ImGui::GetContentRegionAvail().x),112),selected))OpenResource(asset);
                ImGui::SetItemTooltip("%s",ImageDetails(asset.metadata).c_str());
                ImGui::TextWrapped("%s",label.c_str());ImGui::TextDisabled("%s",ImageName(asset).c_str());ImGui::Spacing();ImGui::PopID();
            }
            if(!any)ImGui::TextWrapped(imageSidebar_?"No readable render targets.":"No readable input textures.");
        }
        ImGui::EndChild();ImGui::EndChild();
    }
    }
    ImGui::End();
}
}
