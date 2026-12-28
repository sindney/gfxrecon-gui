#pragma once
// Small vector icons drawn with the window draw list, so they render identically on every host and
// never depend on an emoji font. One button = one icon; the caller keeps the tooltip.
#include <algorithm>
#include <cmath>
#include <imgui.h>

namespace gfx::icons {

// A square icon button. Returns true when clicked; `outMin`/`outSize` describe the button rect.
inline bool Button(const char* id, float size, ImVec2* outMin = nullptr, ImVec2* outSize = nullptr) {
    const bool clicked = ImGui::Button(id, ImVec2(size, size));
    if (outMin) *outMin = ImGui::GetItemRectMin();
    if (outSize) *outSize = ImVec2(size, size);
    return clicked;
}

inline ImU32 Ink() { return ImGui::GetColorU32(ImGuiCol_Text); }

// Circular arrow: "refresh".
inline void Refresh(ImVec2 min, float size, float thickness = 1.6f) {
    auto* draw = ImGui::GetWindowDrawList();
    const ImVec2 c(min.x + size * .5f, min.y + size * .5f);
    const float r = size * .27f;
    // A 300 degree arc leaving a gap on the right, then an arrow head at the arc's end.
    const float start = -2.2f, sweep = 5.2f;
    draw->PathArcTo(c, r, start, start + sweep, 24);
    draw->PathStroke(Ink(), 0, thickness);
    const float end = start + sweep;
    const ImVec2 tip(c.x + std::cos(end) * r, c.y + std::sin(end) * r);
    const ImVec2 dir(-std::sin(end), std::cos(end));   // tangent at the end
    const ImVec2 nrm(std::cos(end), std::sin(end));
    const float h = size * .13f;
    draw->AddTriangleFilled(ImVec2(tip.x + dir.x * h, tip.y + dir.y * h),
                            ImVec2(tip.x - dir.x * h * .6f + nrm.x * h * .8f, tip.y - dir.y * h * .6f + nrm.y * h * .8f),
                            ImVec2(tip.x - dir.x * h * .6f - nrm.x * h * .8f, tip.y - dir.y * h * .6f - nrm.y * h * .8f), Ink());
}

// Clock face: GPU performance.
inline void Clock(ImVec2 min, float size, float thickness = 1.2f) {
    auto* draw = ImGui::GetWindowDrawList();
    const ImVec2 c(min.x + size * .5f, min.y + size * .5f);
    const float r = size * .23f;
    draw->AddCircle(c, r, Ink(), 16, thickness);
    draw->AddLine(c, ImVec2(c.x, c.y - r * .6f), Ink(), thickness);
    draw->AddLine(c, ImVec2(c.x + r * .55f, c.y + r * .2f), Ink(), thickness);
}

// Phone outline with a home indicator: "connected phone".
inline void Phone(ImVec2 min, float size, float thickness = 1.5f) {
    auto* draw = ImGui::GetWindowDrawList();
    const ImVec2 a(min.x + size * .28f, min.y + size * .13f), b(min.x + size * .72f, min.y + size * .87f);
    draw->AddRect(a, b, Ink(), 2, 0, thickness);
    draw->AddLine(ImVec2(a.x + 2, b.y - size * .15f), ImVec2(b.x - 2, b.y - size * .15f), Ink());
    draw->AddCircleFilled(ImVec2(min.x + size * .5f, b.y - size * .075f), 1, Ink());
}

// Eyeglasses: "Program ID".
inline void Glasses(ImVec2 min, float size, float thickness = 1.5f) {
    auto* draw = ImGui::GetWindowDrawList();
    const float y = min.y + size * .54f, r = size * .15f;
    const ImVec2 l(min.x + size * .30f, y), rgt(min.x + size * .70f, y);
    draw->AddCircle(l, r, Ink(), 16, thickness);
    draw->AddCircle(rgt, r, Ink(), 16, thickness);
    draw->AddLine(ImVec2(l.x + r, y - r * .25f), ImVec2(rgt.x - r, y - r * .25f), Ink(), thickness);
    // Temple arms.
    draw->AddLine(ImVec2(l.x - r, y - r * .2f), ImVec2(min.x + size * .12f, y - r * .9f), Ink(), thickness);
    draw->AddLine(ImVec2(rgt.x + r, y - r * .2f), ImVec2(min.x + size * .88f, y - r * .9f), Ink(), thickness);
}

// Filled swatch in a focus reticle: apply Solid to the selected program.
inline void AutoSolid(ImVec2 min, float size) {
    auto* draw = ImGui::GetWindowDrawList();
    const ImVec2 center(min.x + size * .5f, min.y + size * .5f);
    const float r = size * .27f;
    for (float x : {-1.f, 1.f}) for (float y : {-1.f, 1.f}) {
        const ImVec2 corner(center.x + x * r, center.y + y * r);
        draw->AddLine(corner, ImVec2(center.x + x * r * .45f, corner.y), Ink(), 1.5f);
        draw->AddLine(corner, ImVec2(corner.x, center.y + y * r * .45f), Ink(), 1.5f);
    }
    draw->AddCircleFilled(center, size * .11f, Ink());
}

// Filled status dot. Pass a color rather than a glyph; alpha 0 uses the text color.
inline void Dot(ImVec2 min, float size, ImU32 color) {
    if (!(color >> 24)) color = Ink();
    ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(min.x + size * .5f, min.y + size * .5f), size * .30f, color, 16);
}

// Check mark: "replacement observed".
inline void Check(ImVec2 min, float size, ImU32 color = 0, float thickness = 2.0f) {
    if (!(color >> 24)) color = Ink();
    auto* draw = ImGui::GetWindowDrawList();
    const ImVec2 points[] = {{min.x + size * .22f, min.y + size * .52f}, {min.x + size * .42f, min.y + size * .72f},
                             {min.x + size * .78f, min.y + size * .28f}};
    draw->AddPolyline(points, 3, color, 0, thickness);
}

// Cross: "replacement failed".
inline void Cross(ImVec2 min, float size, ImU32 color = 0, float thickness = 2.0f) {
    if (!(color >> 24)) color = Ink();
    auto* draw = ImGui::GetWindowDrawList();
    draw->AddLine(ImVec2(min.x + size * .26f, min.y + size * .26f), ImVec2(min.x + size * .74f, min.y + size * .74f), color, thickness);
    draw->AddLine(ImVec2(min.x + size * .74f, min.y + size * .26f), ImVec2(min.x + size * .26f, min.y + size * .74f), color, thickness);
}

// Circle with a bar: "not available".
inline void NoEntry(ImVec2 min, float size, ImU32 color = 0, float thickness = 1.6f) {
    if (!(color >> 24)) color = Ink();
    auto* draw = ImGui::GetWindowDrawList();
    const ImVec2 c(min.x + size * .5f, min.y + size * .5f);
    const float r = size * .27f;
    draw->AddCircle(c, r, color, 20, thickness);
    draw->AddLine(ImVec2(c.x - r * .7f, c.y - r * .7f), ImVec2(c.x + r * .7f, c.y + r * .7f), color, thickness);
}

// The splitter's hit width, so the layout can reserve exactly the space it takes.
inline float SplitterWidth() { return std::max(ImGui::GetStyle().ItemSpacing.x, 10.0f); }

// A vertical splitter between a document and a side panel, used by the Image panel in both capture
// and live mode so the two feel the same. It takes a hit area at least 10 px wide, draws a line in
// its middle that brightens while hovered or dragged, and shows the resize cursor.
//
// `width` is the side panel's current width (the panel is to the right of the splitter); dragging
// left widens it. Returns the new width while dragging, or the input width otherwise. A
// double-click resets the width to 0, which means "use the default".
//
// The drag applies each frame's mouse delta to the current width. Subtracting the delta from the
// width at drag start instead would snap the panel back every frame and never accumulate.
inline float Splitter(const char* id, float height, float width, float minimum, float maximum) {
    const float grip = SplitterWidth();
    const auto min = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton(id, ImVec2(grip, height));
    const bool active = ImGui::IsItemActive();
    if (ImGui::IsItemHovered() || active) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
    float result = width;
    if (active && ImGui::IsMouseDragging(ImGuiMouseButton_Left))
        result = std::clamp(width - ImGui::GetIO().MouseDelta.x, minimum, std::max(minimum, maximum));
    if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) result = 0;
    ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(min.x + grip * .5f - 1, min.y),
                                              ImVec2(min.x + grip * .5f + 1, min.y + height),
                                              ImGui::GetColorU32(ImGui::IsItemHovered() || active ? ImGuiCol_SeparatorActive : ImGuiCol_Separator));
    return result;
}

} // namespace gfx::icons
