#include "shader.hpp"
#include <cassert>
#include <fstream>
using namespace live;
int main(int argc, char** argv) {
    assert(argc == 3);
    std::ifstream f(argv[1], std::ios::binary | std::ios::ate);
    assert(f && f.tellg() > 0 && f.tellg() % 4 == 0);
    Words w(f.tellg() / 4);
    f.seekg(0);
    f.read((char*)w.data(), w.size() * 4);
    const auto original = w;
    auto s = inspect(w);
    assert(s.color && s.uv);
    for (std::string view : {"solid", "program_id", "tint", "uv", "uv_density"}) {
        auto modified = patch(w, s, view, 0xff00bf);
        assert(!modified.empty() && modified != w);
        assert(w == original && modified[3] > w[3]);
        assert(inspect(modified).color == s.color);
        unsigned widths = 0, oldWidths = 0;
        for (size_t i = 5; i < modified.size(); i += modified[i] >> 16)
            widths += (modified[i] & 65535) == OpFwidth;
        for (size_t i = 5; i < w.size(); i += w[i] >> 16)
            oldWidths += (w[i] & 65535) == OpFwidth;
        assert(widths == oldWidths + (view == "uv_density"));
        std::ofstream out(std::string(argv[2]) + "/" + view + ".spv", std::ios::binary);
        out.write((char*)modified.data(), modified.size() * 4);
        assert(out.good());
    }
    assert(patch(w, s, "unknown", 0).empty());
    auto otherLocation = w;
    for (size_t i = 5; i < w.size(); i += w[i] >> 16) {
        if ((w[i] & 65535) == OpDecorate && (w[i] >> 16) == 4 && w[i + 1] == s.color && w[i + 2] == 30)
            otherLocation[i + 3] = 1;
    }
    assert(!inspect(otherLocation).color);
    s.uv = 0;
    assert(patch(w, s, "uv", 0).empty());
    assert(patch(w, s, "uv_density", 0).empty());
    w[5] = 0;
    assert(!inspect(w).color);
}
