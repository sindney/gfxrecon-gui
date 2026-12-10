#pragma once
#include "analysis/mesh.h"
#include <memory>
#include <functional>
namespace gfx {
class MeshViewer {
public:
    MeshViewer(); ~MeshViewer();
    void SetData(std::shared_ptr<MeshData> data, bool screenSpace = false);
    void Draw(const std::function<void(const std::string&)>& reportProblem = {}, bool postVsAvailable = true);
    void Release();
    bool ScreenSpaceSelected() const;
    size_t ScreenVertexCount() const;
    MeshPosition ScreenVertex(size_t index) const;
    size_t InputVertexCount() const;
    const std::string& Diagnostic() const;
    std::array<uint8_t,4> PreviewCenter() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
