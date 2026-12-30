#pragma once
// Shared inspector widgets extracted from the existing Vulkan Pipeline UI.
#include "analysis/capture.h"
#include "analysis/resources.h"
#include <imgui_internal.h>
#include <algorithm>
#include <array>
#include <functional>
#include <set>
#include <tuple>

namespace gfx::inspection {
inline bool Enabled(const Json& value){return value.is_boolean()?value.get<bool>():value.is_number_integer()?value.get<int64_t>()!=0:false;}
inline std::string StageName(const std::string& stage){
    if(stage.find("TESSELLATION_CONTROL")!=std::string::npos)return "tessellationControl";
    if(stage.find("TESSELLATION_EVALUATION")!=std::string::npos)return "tessellationEvaluation";
    if(stage.find("VERTEX")!=std::string::npos)return "vertex";
    if(stage.find("FRAGMENT")!=std::string::npos)return "fragment";
    if(stage.find("GEOMETRY")!=std::string::npos)return "geometry";
    if(stage.find("COMPUTE")!=std::string::npos)return "compute";
    return stage;
}
inline bool ReferencedBy(const Json& metadata,const std::string& stage){
    if(stage.empty())return true;
    for(const auto* key:{"referenced_by","stages"})if(metadata.contains(key)&&metadata.at(key).is_array()&&!metadata.at(key).empty()){
        const auto& refs=metadata.at(key);return std::find(refs.begin(),refs.end(),Json(stage))!=refs.end();
    }
    const auto reported=metadata.value("stage",std::string{});return reported.empty()||reported=="program"||reported==stage;
}
inline std::string Value(const Json& value) { return value.is_string() ? value.get<std::string>() : value.dump(); }
inline void Flatten(const Json& value, const std::string& prefix, std::vector<std::pair<std::string, std::string>>& rows, unsigned depth = 0) {
    if (rows.size() >= 4000 || depth > 12) return;
    if (value.is_object()) for (auto it = value.begin(); it != value.end(); ++it) {
        if (it.key() == "sType" || it.value().is_null()) continue;
        Flatten(it.value(), prefix.empty() ? it.key() : prefix + " / " + it.key(), rows, depth + 1);
    } else if (value.is_array()) for (size_t i = 0; i < value.size(); ++i) Flatten(value[i], prefix + "[" + std::to_string(i) + "]", rows, depth + 1);
    else rows.emplace_back(prefix, Value(value));
}
inline void Properties(const char* id, const Json& value) {
    if (value.is_null() || value.empty()) { ImGui::TextDisabled("Not recorded / not bound"); return; }
    std::vector<std::pair<std::string, std::string>> rows; Flatten(value, "", rows);
    if (rows.empty()) { ImGui::TextDisabled("Not recorded / not bound"); return; }
    if (ImGui::BeginTable(id, 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_Resizable | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Field", ImGuiTableColumnFlags_WidthStretch, 0.42f);
        ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch, 0.58f); ImGui::TableHeadersRow();
        for (const auto& [field, text] : rows) {
            ImGui::TableNextRow(); ImGui::TableNextColumn(); ImGui::TextWrapped("%s", field.c_str());
            ImGui::TableNextColumn(); ImGui::TextWrapped("%s", text.c_str());
        }
        ImGui::EndTable();
    }
}
inline void Records(const char* id, const Json& value) {
    if (!value.is_array() || value.empty() || !value.front().is_object()) { Properties(id, value); return; }
    std::set<std::string> names;
    for (const auto& row : value) if (row.is_object()) for (auto it = row.begin(); it != row.end(); ++it)
        if (!it.value().is_structured() && !it.value().is_null() && it.key() != "sType") names.insert(it.key());
    if (names.empty() || names.size() > 12) { Properties(id, value); return; }
    if (ImGui::BeginTable(id, static_cast<int>(names.size()), ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollX)) {
        for (const auto& name : names) ImGui::TableSetupColumn(name.c_str(), ImGuiTableColumnFlags_WidthFixed, 130);
        ImGui::TableHeadersRow();
        for (const auto& row : value) { ImGui::TableNextRow(); for (const auto& name : names) {
            ImGui::TableNextColumn(); ImGui::TextUnformatted(row.contains(name) ? Value(row[name]).c_str() : "-");
        } }
        ImGui::EndTable();
    }
}
inline bool StageFlow(int& pipelineView_,const std::array<bool,9>& activeStages,bool d3d12){
    const char* labels[]={"VTX","VS",d3d12?"HS":"TCS",d3d12?"DS":"TES","GS","Rasterizer",d3d12?"PS":"FS","FB","CS"};
    ImGui::BeginChild("stage-flow",ImVec2(0,ImGui::GetFrameHeight()+20),ImGuiChildFlags_None,ImGuiWindowFlags_HorizontalScrollbar|ImGuiWindowFlags_NoScrollWithMouse);
    const float width=std::max(58.0f,(ImGui::GetContentRegionAvail().x-8*(ImGui::GetFontSize()+14))/9);
    bool changedStage=false;
    for(int i=0;i<9;++i){
        if(i){ImGui::SameLine(0,6);ImGui::TextDisabled(i==8?"|":"\xe2\x86\x92");ImGui::SameLine(0,6);}
        const bool active=activeStages[i];
        ImGui::BeginDisabled(!active);
        const bool selected=pipelineView_==i;
        if(selected)ImGui::PushStyleColor(ImGuiCol_Button,ImGui::GetStyleColorVec4(ImGuiCol_HeaderActive));
        if(ImGui::Button(labels[i],ImVec2(i==5?std::max(width,85.0f):width,ImGui::GetFrameHeight()))){pipelineView_=i;changedStage=true;}
        if(selected)ImGui::PopStyleColor();
        ImGui::EndDisabled();
        if(!active)ImGui::SetItemTooltip("Not bound in this pipeline");
    }
    if(ImGui::IsWindowHovered()&&ImGui::GetIO().MouseWheel!=0)ImGui::SetScrollX(ImGui::GetScrollX()-ImGui::GetIO().MouseWheel*80);
    ImGui::EndChild();
    return changedStage;
}
}
