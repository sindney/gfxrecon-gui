#include "gui/workspace.h"
#include <algorithm>

namespace gfx {
namespace {
std::string EventTitle(const Event& event) {
    auto title = std::to_string(event.block) + "  " + event.name;
    if (event.drawCounts) {
        const auto& counts = *event.drawCounts;
        title += counts.triangles ? " (" + std::to_string(*counts.triangles) + " tris)" :
            " (" + std::to_string(counts.elements) + (counts.indexed ? " indices)" : " vertices)");
    }
    return title;
}

void DrawEventDetails(const Event& event) {
    if (!event.label.empty()) ImGui::TextUnformatted(event.label.c_str());
    if (!event.drawCounts) return;
    const auto& counts = *event.drawCounts;
    ImGui::TextUnformatted(event.name.c_str());
    ImGui::Text("%s per instance: %llu", counts.indexed ? "Indices" : "Vertices",
        static_cast<unsigned long long>(counts.elements));
    ImGui::Text("Instances: %u", counts.instances);
    if (counts.triangles) {
        ImGui::Text("Triangles from draw arguments: %llu", static_cast<unsigned long long>(*counts.triangles));
        if (counts.indexed) ImGui::TextDisabled("Primitive restart can reduce the triangle count.");
    }
}

std::string Scope(const Execution& execution, const Event& event, bool gles) {
    if (gles) return "FBO " + std::to_string(event.commandBuffer);
    std::string name;
    if (!execution.primary && !execution.invocations.empty()) name = "Execute #" + std::to_string(execution.invocations.back().execute);
    else {
        const auto scope = std::find_if(execution.invocations.rbegin(), execution.invocations.rend(), [](const auto& i) { return !i.renderScope.empty(); });
        name = scope != execution.invocations.rend() ? "Render scope #" + std::to_string(scope->renderScope.front()) : "Compute / transfer";
    }
    name += " / CB " + std::to_string(event.commandBuffer);
    if (!event.label.empty()) name += " / " + event.label;
    return name;
}
}
void Workspace::DrawEvents() {
    ImGui::Begin("Events");
    const float buttonSize = ImGui::GetFrameHeight();
    ImGui::SetNextItemWidth(-buttonSize * 3 - ImGui::GetStyle().ItemSpacing.x * 3);
    if (ImGui::InputTextWithHint("##event-filter", "Find API, block, label, object...", eventFilter_.InputBuf, IM_ARRAYSIZE(eventFilter_.InputBuf))) {
        eventFilter_.Build(); filterDirty_ = true;
    }
    ImGui::SameLine();
    if (ImGui::ArrowButton("Filters", ImGuiDir_Down)) ImGui::OpenPopup("event-filters");
    ImGui::SetItemTooltip("Event filters");
    ImGui::SameLine();
    if (ImGui::Button("##event-perf", ImVec2(buttonSize, buttonSize))) OpenPerformance();
    // Draw the icons so they also work with fonts without emoji glyphs.
    const auto rect = ImGui::GetItemRectMin();
    const float radius = buttonSize * 0.23f;
    const ImVec2 clock(rect.x + buttonSize * 0.5f, rect.y + buttonSize * 0.5f);
    const auto color = ImGui::GetColorU32(ImGuiCol_Text);
    auto* draw = ImGui::GetWindowDrawList();
    draw->AddCircle(clock, radius, color, 16, 1.2f);
    draw->AddLine(clock, ImVec2(clock.x, clock.y - radius * 0.6f), color, 1.2f);
    draw->AddLine(clock, ImVec2(clock.x + radius * 0.55f, clock.y + radius * 0.2f), color, 1.2f);
    ImGui::SetItemTooltip("GPU performance: frame timestamps, optional counters and plots");
    ImGui::SameLine();
    if (ImGui::Button("##event-replay-device", ImVec2(buttonSize, buttonSize))) RequestReplayDevice();
    const auto phone = ImGui::GetItemRectMin();
    const ImVec2 a(phone.x + buttonSize * .28f, phone.y + buttonSize * .13f),
                 b(phone.x + buttonSize * .72f, phone.y + buttonSize * .87f);
    draw->AddRect(a, b, color, 2, 0, 1.5f);
    draw->AddLine(ImVec2(a.x + 2, b.y - buttonSize * .15f), ImVec2(b.x - 2, b.y - buttonSize * .15f), color);
    draw->AddCircleFilled(ImVec2(phone.x + buttonSize * .5f, b.y - buttonSize * .075f), 1, color);
    ImGui::SetItemTooltip("Replay device: %s\nClick to select a replay device.", ReplayDeviceLabel().c_str());
    if (ImGui::BeginPopup("event-filters")) {
        filterDirty_ |= ImGui::Checkbox("Draw / dispatch only", &onlyDraws_);
        if (ImGui::Checkbox("Submitted executions", &submittedOnly_)) { filterDirty_ = true; selectedExecution_ = -1; }
        ImGui::EndPopup();
    }
    if (!capture_) { ImGui::TextWrapped("Open a capture to inspect its Vulkan calls and submitted executions."); ImGui::End(); return; }
    if (filterDirty_) {
        filteredRows_.clear(); executionTree_.clear();
        const auto count = submittedOnly_ ? capture_->executions.size() : capture_->events.size();
        for (size_t i = 0; i < count; ++i) {
            const auto eventIndex = submittedOnly_ ? capture_->executions[i].event : i;
            const auto& event = capture_->events[eventIndex];
            const auto frame = submittedOnly_ ? capture_->executions[i].frame : event.frame;
            if (frame_ && frame != static_cast<uint32_t>(frame_)) continue;
            if (onlyDraws_ && !event.draw) continue;
            if (!eventFilter_.PassFilter(capture_->SearchText(eventIndex).c_str())) continue;
            filteredRows_.push_back(i);
            if (submittedOnly_) {
                const auto& execution = capture_->executions[i];
                executionTree_[frame][execution.submit][Scope(execution, event, capture_->IsGlTrace())].push_back(i);
            }
        }
        filterDirty_ = false;
    }
    ImGui::BeginChild("event-list", ImVec2(0, -ImGui::GetFrameHeightWithSpacing()), ImGuiChildFlags_None, ImGuiWindowFlags_HorizontalScrollbar);
    if (!submittedOnly_) {
        ImGuiListClipper clipper; clipper.Begin(static_cast<int>(filteredRows_.size()));
        while (clipper.Step()) for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
            const auto index = filteredRows_[row]; const auto& event = capture_->events[index];
            ImGui::PushID(static_cast<int>(index));
            if (ImGui::Selectable(EventTitle(event).c_str(), selectedEvent_ == index)) {
                int occurrence=-1;bool ambiguous=false;
                if(event.draw)for(size_t i=0;i<capture_->executions.size();++i)if(capture_->executions[i].event==index&&(!frame_||capture_->executions[i].frame==static_cast<uint32_t>(frame_))){if(occurrence>=0){ambiguous=true;break;}occurrence=static_cast<int>(i);}
                if(occurrence>=0&&!ambiguous)SelectExecution(static_cast<size_t>(occurrence),true);
                else{SelectEvent(index);if(event.draw)status_=ambiguous?"Choose a submitted occurrence to inspect this repeated command.":"This recording has no submitted occurrence in the selected frame.";}
            }
            if ((!event.label.empty() || event.drawCounts) && ImGui::BeginItemTooltip()) {
                DrawEventDetails(event);
                ImGui::EndTooltip();
            }
            ImGui::PopID();
        }
    } else {
        const auto* selected = selectedExecution_ >= 0 ? &capture_->executions.at(selectedExecution_) : nullptr;
        for (const auto& [frame, submissions] : executionTree_) {
            ImGui::PushID(static_cast<int>(frame));
            if (revealExecution_ && selected && selected->frame == frame) ImGui::SetNextItemOpen(true);
            else ImGui::SetNextItemOpen(true, ImGuiCond_Once);
            if (ImGui::TreeNode(("Frame " + std::to_string(frame)).c_str())) {
                for (const auto& [submit, scopes] : submissions) {
                    const auto submitLabel = "Submit " + std::to_string(submit);
                    if (revealExecution_ && selected && selected->submit == submit) ImGui::SetNextItemOpen(true);
                    else ImGui::SetNextItemOpen(true, ImGuiCond_Once);
                    if (ImGui::TreeNode(submitLabel.c_str())) {
                        for (const auto& [scope, indices] : scopes) {
                            ImGui::PushID(static_cast<int>(std::hash<std::string>{}(scope)));
                            if (revealExecution_ && std::find(indices.begin(), indices.end(), static_cast<size_t>(std::max(0, selectedExecution_))) != indices.end()) ImGui::SetNextItemOpen(true);
                            else ImGui::SetNextItemOpen(true, ImGuiCond_Once);
                            if (ImGui::TreeNodeEx("scope", 0, "%s", scope.c_str())) {
                                ImGuiListClipper clipper; clipper.Begin(static_cast<int>(indices.size()));
                                while (clipper.Step()) for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
                                    const auto index = indices[row]; const auto& execution = capture_->executions[index]; const auto& event = capture_->events[execution.event];
                                    ImGui::PushID(static_cast<int>(index));
                                    if (ImGui::Selectable(EventTitle(event).c_str(), selectedExecution_ == static_cast<int>(index))) SelectExecution(index, true);
                                    const char* fetchStatus = nullptr;
                                    if(selectedExecution_==static_cast<int>(index)){
                                        const auto min=ImGui::GetItemRectMin(),max=ImGui::GetItemRectMax();
                                        const ImU32 colors[]={IM_COL32(128,136,144,255),IM_COL32(244,192,65,255),IM_COL32(75,196,116,255),IM_COL32(237,90,90,255),IM_COL32(238,163,58,255)};
                                        ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(max.x-10,(min.y+max.y)*.5f),3,colors[static_cast<int>(ExecutionState(index))],16);
                                        if(ImGui::IsMouseHoveringRect(ImVec2(max.x-18,min.y),max)){
                                            const auto status=executionStatuses_.find(index);
                                            fetchStatus=status==executionStatuses_.end()?"No fetch requested":status->second.detail.c_str();
                                        }
                                    }
                                    if (ImGui::BeginItemTooltip()) {
                                        ImGui::Text("Recorded block %llu, CB %llu, generation %llu\nExecuted in submit %llu, frame %u",
                                            event.block, event.commandBuffer, execution.generation, execution.submit, execution.frame);
                                        DrawEventDetails(event);
                                        if (fetchStatus) ImGui::TextUnformatted(fetchStatus);
                                        ImGui::EndTooltip();
                                    }
                                    ImGui::PopID();
                                }
                                ImGui::TreePop();
                            }
                            ImGui::PopID();
                        }
                        ImGui::TreePop();
                    }
                }
                ImGui::TreePop();
            }
            ImGui::PopID();
        }
        revealExecution_ = false;
    }
    ImGui::EndChild();
    if (capture_->IsGlTrace())
        ImGui::TextDisabled("%s (apitrace) | %zu calls | %zu draws", capture_->IsDesktopGl() ? "OpenGL" : "OpenGL ES",
                            capture_->events.size(), capture_->executions.size());
    else
        ImGui::TextDisabled("%zu calls | %zu executions", capture_->events.size(), capture_->executions.size());
    ImGui::SetItemTooltip("Frame numbers are capture-relative. Detailed records are loaded on demand.");
    ImGui::End();
}
} // namespace gfx
