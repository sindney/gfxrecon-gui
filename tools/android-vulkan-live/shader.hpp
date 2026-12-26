#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace live {
// SPIR-V core instruction numbers used by this deliberately narrow transform.
// Keep the device library independent of a host compiler or disassembler.
enum Opcode : uint32_t {
    OpLine = 8,
    OpExtInstImport = 11,
    OpExtInst = 12,
    OpMemoryModel = 14,
    OpEntryPoint = 15,
    OpTypeBool = 20,
    OpTypeFloat = 22,
    OpTypeVector = 23,
    OpTypePointer = 32,
    OpConstant = 43,
    OpFunction = 54,
    OpVariable = 59,
    OpLoad = 61,
    OpStore = 62,
    OpDecorate = 71,
    OpCompositeConstruct = 80,
    OpCompositeExtract = 81,
    OpImageSampleImplicitLod = 87,
    OpImageSampleExplicitLod = 88,
    OpFAdd = 129,
    OpFSub = 131,
    OpFMul = 133,
    OpFMod = 141,
    OpSelect = 169,
    OpFOrdLessThan = 184,
    OpFwidth = 209,
    OpLabel = 248,
    OpNoLine = 317
};
enum Glsl450 : uint32_t { Floor = 8, Exp2 = 29, Log2 = 30, FMax = 40, FClamp = 43 };
using Words = std::vector<uint32_t>;
struct Outputs {
    uint32_t color = 0, scalar = 0, vec4 = 0, uv = 0, vec2 = 0;
};
// Only accept direct writes of a floating vec4 at location 0. For UV modes
// require an actual vec2 sampler coordinate loaded directly from a varying.
inline Outputs inspect(const Words& w) {
    if (w.size() < 6 || w[0] != 0x07230203 || w[3] > 0x3f0000) return {};
    std::unordered_map<uint32_t, uint32_t> ptr, types, loc, storage, load, components, elem;
    std::vector<uint32_t> samples;
    uint32_t scalar = 0, entries = 0, entry = 0, function = 0;
    for (size_t i = 5; i < w.size();) {
        auto p = &w[i];
        auto n = p[0] >> 16, op = p[0] & 65535;
        if (!n || n > w.size() - i) return {};
        if (op == OpEntryPoint && n >= 4) {
            if (p[1] != 4) return {};
            ++entries;
            entry = p[2];
        }
        if (op == OpFunction && n < 5) return {};
        if (op == OpTypeFloat && n == 3 && p[2] == 32) scalar = p[1];
        if (op == OpTypeVector && n == 4) {
            components[p[1]] = p[3];
            elem[p[1]] = p[2];
        }
        if (op == OpTypePointer && n == 4) ptr[p[1]] = p[3];
        if (op == OpVariable && n >= 4) {
            storage[p[2]] = p[3];
            types[p[2]] = ptr[p[1]];
        }
        if (op == OpDecorate && n == 4 && p[2] == 30) loc[p[1]] = p[3];
        if (op == OpLoad && n >= 4) load[p[2]] = p[3];
        if ((op == OpImageSampleImplicitLod || op == OpImageSampleExplicitLod) && n >= 5)
            samples.push_back(load[p[4]]);
        i += n;
    }
    if (entries != 1 || !scalar) return {};
    Outputs s;
    for (auto [id, location] : loc) {
        const auto t = types[id];
        if (storage[id] == 3 && location == 0) {
            if (s.color || components[t] != 4 || elem[t] != scalar) return {};
            s.color = id;
            s.scalar = scalar;
            s.vec4 = t;
        }
    }
    for (auto id : samples) {
        const auto t = types[id];
        if (storage[id] == 1 && loc.count(id) && components[t] == 2 && elem[t] == scalar) {
            if (!s.uv || loc[id] < loc[s.uv]) {
                s.uv = id;
                s.vec2 = t;
            }
        }
    }
    bool stored = false;
    if (s.color)
        for (size_t i = 5; i < w.size(); i += w[i] >> 16) {
            if ((w[i] & 65535) == OpFunction) function = w[i + 2];
            if ((w[i] & 65535) == OpStore && (w[i] >> 16) >= 3 && w[i + 1] == s.color) {
                if (function != entry) return {};
                stored = true;
            }
        }
    return stored ? s : Outputs{};
}
// Retain control flow, discard, resource bindings, specialization and other outputs.
// All generated ids are fresh. Only the operand of a targeted OpStore changes.
inline Words patch(const Words& w, const Outputs& s, const std::string& view, uint32_t rgb) {
    const bool uv = view == "uv" || view == "uv_density";
    if (w.size() < 6 || !s.color || (uv && !s.uv) ||
        (!uv && view != "solid" && view != "tint" && view != "program_id"))
        return {};
    Words out(w.begin(), w.begin() + 5), constants;
    uint32_t bound = w[3];
    const bool density = view == "uv_density";
    uint32_t glsl = 0, entry = 0, boolean = 0;
    // Derivatives must be evaluated at the start of main, before a divergent
    // branch or discard. Reuse existing imports and non-aggregate types.
    if (density)
        for (size_t i = 5; i < w.size(); i += w[i] >> 16) {
            uint32_t op = w[i] & 65535, n = w[i] >> 16;
            if (op == OpExtInstImport && n >= 6 && !std::memcmp(&w[i + 2], "GLSL.std.450", 13))
                glsl = w[i + 1];
            if (op == OpEntryPoint) entry = w[i + 2];
            if (op == OpTypeBool && n == 2) boolean = w[i + 1];
        }
    if (density && !boolean) {
        boolean = bound++;
        constants.insert(constants.end(), {(2u << 16) | OpTypeBool, boolean});
    }
    auto emit = [&](Words& dst, uint32_t op, uint32_t type, std::initializer_list<uint32_t> values) {
        uint32_t id = bound++;
        dst.insert(dst.end(), {(uint32_t(values.size() + 3) << 16) | op, type, id});
        dst.insert(dst.end(), values);
        return id;
    };
    auto number = [&](float f) {
        uint32_t v;
        std::memcpy(&v, &f, 4);
        return emit(constants, OpConstant, s.scalar, {v});
    };
    uint32_t c[] = {number(((rgb >> 16) & 255) / 255.f), number(((rgb >> 8) & 255) / 255.f),
                    number((rgb & 255) / 255.f)};
    auto one = number(1), zero = number(0), weight = number(.6f), base = number(.4f), scale = number(8),
         two = number(2);
    auto lo = number(-16), hi = number(16), minimum = number(1e-12f), flat = number(1e-9f);
    auto dark = number(.52f), range = number(.30f);
    uint32_t amber[] = {number(.9f), number(.57f), number(.16f)};
    auto v4 = [&](uint32_t a, uint32_t b, uint32_t d, uint32_t e) {
        return emit(out, OpCompositeConstruct, s.vec4, {a, b, d, e});
    };
    auto component = [&](uint32_t v, uint32_t i) { return emit(out, OpCompositeExtract, s.scalar, {v, i}); };
    auto math = [&](uint32_t op, uint32_t a, uint32_t b) { return emit(out, op, s.scalar, {a, b}); };
    auto ext = [&](uint32_t op, uint32_t v) { return emit(out, OpExtInst, s.scalar, {glsl, op, v}); };
    bool declarations = false, changed = false, firstBlock = false;
    uint32_t function = 0, checker = 0;
    for (size_t i = 5; i < w.size();) {
        uint32_t n = w[i] >> 16, op = w[i] & 65535;
        if (!n || n > w.size() - i) return {};
        if (density && op == OpMemoryModel && !glsl) {
            glsl = bound++;
            out.insert(out.end(),
                       {(6u << 16) | OpExtInstImport, glsl, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0});
        }
        if (op == OpFunction) function = w[i + 2];
        if (op == OpFunction && !declarations) {
            out.insert(out.end(), constants.begin(), constants.end());
            declarations = true;
        }
        if (density && function == entry && !checker) {
            if (op == OpLabel)
                firstBlock = true;
            else if (firstBlock && op != OpVariable && op != OpLine && op != OpNoLine) {
                if (!glsl) return {};
                const auto coord = emit(out, OpLoad, s.vec2, {s.uv});
                const auto width = emit(out, OpFwidth, s.vec2, {coord}); // OpFwidth
                auto rate =
                    emit(out, OpExtInst, s.scalar, {glsl, FMax, component(width, 0), component(width, 1)});
                auto safe = emit(out, OpExtInst, s.scalar, {glsl, FMax, rate, minimum});
                // exp2(clamp(floor(-log2(16 * max(rate, 1e-12))), -16, 16))
                auto power = ext(Floor, math(OpFSub, zero, ext(Log2, math(OpFMul, hi, safe))));
                auto frequency = ext(Exp2, emit(out, OpExtInst, s.scalar, {glsl, FClamp, power, lo, hi}));
                auto cell = [&](int i) { return ext(Floor, math(OpFMul, component(coord, i), frequency)); };
                auto parity = math(OpFMod, math(OpFAdd, cell(0), cell(1)), two);
                auto gray = math(OpFAdd, dark, math(OpFMul, parity, range));
                auto constant = emit(out, OpFOrdLessThan, boolean, {rate, flat});
                auto channel = [&](int i) {
                    return emit(out, OpSelect, s.scalar, {constant, amber[i], gray});
                };
                checker = v4(channel(0), channel(1), channel(2), one);
            }
        }
        if (op == OpStore && n >= 3 && w[i + 1] == s.color) {
            if (!declarations) return {};
            auto value = w[i + 2];
            if (density) {
                if (!checker || function != entry) return {};
                value = checker;
            } else if (uv) {
                auto coord = emit(out, OpLoad, s.vec2, {s.uv});
                auto gradient = [&](int i) {
                    return math(OpFMod, math(OpFMul, component(coord, i), scale), one);
                };
                value = v4(gradient(0), gradient(1), zero, one);
            } else if (view == "tint") {
                auto mix = [&](int k) {
                    return math(OpFAdd, math(OpFMul, component(value, k), base), math(OpFMul, c[k], weight));
                };
                value = v4(mix(0), mix(1), mix(2), component(value, 3));
            } else
                value = v4(c[0], c[1], c[2], one);
            out.insert(out.end(), w.begin() + i, w.begin() + i + n);
            out[out.size() - n + 2] = value;
            changed = true;
        } else
            out.insert(out.end(), w.begin() + i, w.begin() + i + n);
        i += n;
    }
    out[3] = bound;
    return changed ? out : Words{};
}
} // namespace live
