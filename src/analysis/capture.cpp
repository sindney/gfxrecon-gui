#include "analysis/index.h"
#include "analysis/state.h"

#include <fstream>
#include <stdexcept>
#include <unordered_map>
#include <functional>
#include <algorithm>
#include <charconv>
#include <limits>

namespace gfx {
bool IsGlFrameBoundary(std::string_view name) {
    return name == "eglSwapBuffers" || name == "eglSwapBuffersWithDamageEXT" || name == "eglSwapBuffersWithDamageKHR" ||
        name == "CGLFlushDrawable" || name == "SwapBuffers" || name == "wglSwapBuffers" ||
        name == "wglSwapLayerBuffers" || name == "wglSwapMultipleBuffers" ||
        name == "glXSwapBuffers" || name == "glXSwapBuffersMscOML";
}
namespace {
std::optional<uint32_t> GlesCount(const Json& value) {
    if (!value.is_number_integer()) return {};
    const auto count = value.get<uint64_t>();
    if (count > (std::numeric_limits<int32_t>::max)()) return {};
    return static_cast<uint32_t>(count);
}

std::optional<DrawCounts> CountGlesDraw(const std::string& name, const Json& args) {
    if (name.find("Indirect") != std::string::npos) return {};
    auto count = args.value("count", Json{});
    const bool multi = name.rfind("glMultiDraw", 0) == 0;
    if (multi) {
        const auto draws = GlesCount(args.value("drawcount", Json{}));
        if (!draws) return {};
        if (count.is_string()) {
            auto text = count.get<std::string>();
            // apitrace prints a one-element array as &value and longer arrays in braces.
            if (text.size() >= 2 && text.front() == '{' && text.back() == '}') {
                text.front() = '['; text.back() = ']';
            } else if (!text.empty() && text.front() == '&') {
                text.front() = '['; text.push_back(']');
            }
            count = Json::parse(text, nullptr, false);
        }
        if (*draws == 0) count = Json::array();
        if (!count.is_array() || count.size() != *draws) return {};
    }

    DrawCounts result;
    result.indexed = name.find("Elements") != std::string::npos;
    if (name.find("Instanced") != std::string::npos) {
        const auto instances = GlesCount(args.value("instancecount", args.value("primcount", Json{})));
        if (!instances) return {};
        result.instances = *instances;
    }
    const auto mode = args.value("mode", Json{});
    auto numericMode = GlesCount(mode).value_or(0);
    if (mode.is_string()) {
        const auto& text = mode.get_ref<const std::string&>();
        if (text == "GL_TRIANGLES") numericMode = 4;
        else if (text == "GL_TRIANGLE_STRIP") numericMode = 5;
        else if (text == "GL_TRIANGLE_FAN") numericMode = 6;
        else if (text.rfind("0x", 0) == 0 || text.rfind("0X", 0) == 0) {
            const auto parsed = std::from_chars(text.data() + 2, text.data() + text.size(), numericMode, 16);
            if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size()) numericMode = 0;
        }
    }
    if (numericMode >= 4 && numericMode <= 6) result.triangles = 0;
    const auto add = [&](const Json& value) {
        const auto elements = GlesCount(value);
        if (!elements) return false;
        result.elements += *elements;
        if (result.triangles) *result.triangles += numericMode == 4 ? *elements / 3 : *elements - std::min(*elements, 2u);
        return true;
    };
    if (multi) {
        if (!std::all_of(count.begin(), count.end(), add)) return {};
    } else if (!add(count)) {
        return {};
    }
    if (result.triangles) *result.triangles *= result.instances;
    return result;
}

bool ReadLine(std::istream& input, std::string& line) {
    line.clear();
    for (;;) {
        char chunk[4096]; input.getline(chunk, sizeof(chunk));
        const auto read = input.gcount();
        if (!read && input.eof()) return !line.empty();
        const bool delimiter = !input.fail() && !input.eof();
        const auto count = static_cast<size_t>(read - (delimiter ? 1 : 0));
        if (line.size() + count > 64 * 1024 * 1024) throw std::runtime_error("Capture record exceeds 64 MiB limit");
        line.append(chunk, count);
        if (delimiter || input.eof()) return true;
        if (input.bad()) throw std::runtime_error("I/O failure reading capture record");
        input.clear(input.rdstate() & ~std::ios::failbit);
    }
}
uint64_t Id(const Json& object, const char* key) {
    if (!object.is_object() || !object.contains(key)) return 0;
    const auto& v = object[key];
    if (v.is_number_unsigned()) return v.get<uint64_t>();
    if (v.is_number_integer() && v.get<int64_t>() >= 0) return v.get<uint64_t>();
    return 0;
}
std::string Str(const Json& object, const char* key, const std::string& fallback = {}) {
    if (!object.is_object() || !object.contains(key)) return fallback;
    const auto& v = object[key];
    return v.is_string() ? v.get<std::string>() : v.is_null() ? fallback : v.dump();
}
std::string Stage(const Json& s) {
    if (s.is_string()) return s.get<std::string>();
    if (s.is_number()) {
        switch (s.get<uint32_t>()) {
        case 1: return "VK_SHADER_STAGE_VERTEX_BIT";
        case 16: return "VK_SHADER_STAGE_FRAGMENT_BIT";
        case 32: return "VK_SHADER_STAGE_COMPUTE_BIT";
        }
    }
    return s.dump();
}
} // namespace
Json Execution::DumpRequest() const {
    if (!valid) throw std::runtime_error(unavailable);
    if (!begin || !submit) throw std::runtime_error("Execution has no resolved command-buffer recording/submission");
    Json result{{"BeginCommandBuffer", Json::array()}, {"QueueSubmit", Json::array()}};
    if (invocations.empty()) {
        if (!primary) throw std::runtime_error("Secondary invocation context is unavailable");
        result["BeginCommandBuffer"].push_back(begin); result["QueueSubmit"].push_back(submit);
    } else for (auto it = invocations.rbegin(); it != invocations.rend(); ++it) {
        if (!it->begin) throw std::runtime_error("A command-buffer recording in this invocation is unresolved");
        result["BeginCommandBuffer"].push_back(it->begin); result["QueueSubmit"].push_back(submit);
    }
    return result;
}
Json Capture::ReadEvent(size_t i) const {
    const auto& e = events.at(i);
    std::ifstream input(jsonl, std::ios::binary);
    input.seekg(static_cast<std::streamoff>(e.offset));
    std::string line;
    if (!ReadLine(input, line)) throw std::runtime_error("Capture record is no longer readable");
    return Json::parse(line);
}
void ReadIndexedGlesDrawCounts(Capture& capture, const std::atomic_bool* cancel) {
    if (!capture.IsGlTrace()) return;
    std::ifstream input(capture.jsonl, std::ios::binary);
    std::string line;
    for (auto& event : capture.events) {
        if (!event.draw || event.name.rfind("glDispatch", 0) == 0 || event.name.find("Indirect") != std::string::npos) continue;
        if (cancel && cancel->load()) throw std::runtime_error("GLES draw count read cancelled");
        input.seekg(static_cast<std::streamoff>(event.offset));
        if (!ReadLine(input, line)) throw std::runtime_error("Indexed GLES draw record is no longer readable");
        const auto record = Json::parse(line);
        const auto& call = record.at("function");
        if (const auto args = call.find("args"); args != call.end() && args->is_object())
            event.drawCounts = CountGlesDraw(event.name, *args);
    }
}
std::string Capture::SearchText(size_t index) const {
    const auto& event = events.at(index);
    std::string text = std::to_string(event.block) + " " + event.name + " " + event.label;
    const auto pipeline = objects.find(event.pipeline);
    if (pipeline != objects.end()) text += " " + pipeline->second.name;
    for (const auto id : event.objects) {
        text += " " + std::to_string(id);
        const auto object = objects.find(id);
        if (object != objects.end()) text += " " + object->second.name;
    }
    return text;
}
std::string Capture::ModuleEditLimitation(uint64_t module) const {
    if (!module) return "Inline and shader-object replacement identities are not validated; an ordinary captured shader module is required.";
    for (const auto& event : events) if (event.name.find("PipelineBinar") != std::string::npos)
        return "Captured pipeline binaries may bypass shader replacement. Editing is disabled for this capture until binary invalidation is validated.";
    bool referenced = false;
    for (const auto& [pipeline, stages] : pipelines) {
        if (std::none_of(stages.begin(), stages.end(), [&](const auto& stage) { return stage.module == module; })) continue;
        referenced = true;
        const auto info = pipelineInfo.find(pipeline);
        if (info == pipelineInfo.end()) return "Referencing pipeline creation information is unavailable; replacement scope cannot be verified.";
        const auto text = info->second.dump();
        for (const auto token : {"PIPELINE_LIBRARY_CREATE_INFO", "GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO", "PIPELINE_BINARY_INFO", "SHADER_MODULE_CREATE_INFO"})
            if (text.find(token) != std::string::npos) return "A referencing pipeline uses an unvalidated library, inline module, or binary path. Editing is disabled for this module.";
    }
    return referenced ? "" : "No verified ordinary pipeline reference exists for this module.";
}
Json Capture::DumpRequest(size_t index) const {
    const auto& execution = executions.at(index);
    auto request = execution.DumpRequest();
    const auto& event = events.at(execution.event);
    // Upstream selectors identify calls and submissions, but not two identical
    // CB references inside a single submit/execute array. Never pick a neighbor.
    for (size_t other = 0; other < executions.size(); ++other) {
        if (other == index || executions[other].event != execution.event || executions[other].submit != execution.submit) continue;
        const auto& contexts = executions[other].invocations;
        if (contexts.size() != execution.invocations.size()) continue;
        bool same = true;
        for (size_t level = 0; level < contexts.size(); ++level)
            same &= contexts[level].begin == execution.invocations[level].begin && contexts[level].execute == execution.invocations[level].execute;
        if (same) throw std::runtime_error("Repeated identical command-buffer references in one submission cannot be uniquely selected by this replay backend");
    }
    const bool dispatch = event.name.rfind("vkCmdDispatch", 0) == 0;
    const char* operation = dispatch ? "Dispatch" : "Draw";
    request[operation] = Json::array(); request["RenderPass"] = Json::array();
    const auto contexts = execution.invocations.empty() ? std::vector<Invocation>{{event.commandBuffer, execution.begin, execution.generation, 0, 0, execution.renderScope}} : execution.invocations;
    bool scope = false;
    for (size_t n = contexts.size(); n > 0; --n) {
        const auto level = n - 1;
        request[operation].push_back(level == contexts.size() - 1 ? Json::array({event.block}) : Json::array());
        request["RenderPass"].push_back(Json::array({contexts[level].renderScope}));
        scope |= contexts[level].renderScope.size() >= 2;
        if (contexts.size() > 1) {
            if (!request.contains("ExecuteCommands")) request["ExecuteCommands"] = Json::array();
            request["ExecuteCommands"].push_back(level + 1 < contexts.size() ?
                Json::array({Json::array({contexts[level + 1].execute, contexts[level + 1].begin})}) : Json::array({Json::array()}));
        }
    }
    if (!dispatch && !scope) throw std::runtime_error("Draw has no complete resolved render scope");
    if (dispatch) request.erase("RenderPass");
    return request;
}

std::shared_ptr<Capture> ReadCapture(const std::filesystem::path& file, const std::atomic_bool* cancel) {
    std::ifstream input(file, std::ios::binary);
    if (!input) throw std::runtime_error("Cannot open converted capture: " + file.u8string());
    auto capture = std::make_shared<Capture>();
    capture->jsonl = file;
    capture->source = file;
    StateTracker state(*capture);
    std::unordered_map<uint64_t, uint64_t> boundGraphics, boundCompute;
    struct Recording {
        uint64_t begin = 0, generation = 0;
        size_t currentScope = static_cast<size_t>(-1);
        std::vector<std::vector<uint64_t>> scopes;
        struct Command { size_t event; size_t scope; std::vector<uint64_t> secondary; std::vector<uint64_t> versions; };
        std::vector<Command> commands;
    };
    std::unordered_map<uint64_t, Recording> recordings;
    std::unordered_map<uint64_t, uint64_t> commandPools, versions;
    uint32_t frame = 1, markerFrame = 1;
    uint64_t warmupFrames = 0;
    uint64_t glFbo = 0, glProgram = 0;
    std::string glMarker;
    struct GlBindings { uint64_t fbo = 0, program = 0; std::string marker; };
    std::unordered_map<std::string, GlBindings> glContexts;
    std::unordered_map<uint64_t, std::string> glCurrentContexts;
    std::string glContext;
    std::shared_ptr<const Json> glState;
    bool glStateDirty = true;
    size_t lineNumber = 0;
    std::string line;
    for (;;) {
        if (cancel && cancel->load()) throw std::runtime_error("Import cancelled");
        const auto offset = input.tellg();
        if (!ReadLine(input, line)) break;
        ++lineNumber;
        if (line.empty() || line == "\r") continue;
        if (line.size() > 64 * 1024 * 1024) throw std::runtime_error("Capture record exceeds 64 MiB limit");
        Json record;
        try { record = Json::parse(line); }
        catch (const Json::exception& e) {
            throw std::runtime_error("Invalid JSONL at line " + std::to_string(lineNumber) + ": " + e.what());
        }
        if (record.contains("header")) {
            capture->header = record["header"];
            if (capture->IsGles()) {
                capture->android = true;
                const auto replay = capture->header.value("replay", Json::object());
                warmupFrames = replay.value("indexed_window", false) ? 0 : replay.value("warmup_frames", uint64_t{0});
            }
            continue;
        }
        if (record.contains("state") && record["state"].is_object()) {
            const auto marker = record["state"].value("marker_type", std::string{});
            if (marker != "BeginMarker" && marker != "EndMarker") throw std::runtime_error("Unknown state snapshot marker");
            capture->header["inspector_snapshot_application_frame"] = Id(record["state"], "frame_number");
            continue;
        }
        if (record.contains("frame")) {
            const auto& marker = record["frame"];
            if (marker.value("marker_type", std::string{}) == "EndMarker") {
                const auto number = Id(marker, "frame_number");
                if (markerFrame == UINT32_MAX) throw std::runtime_error("Capture-relative frame number exceeds supported range");
                capture->header["inspector_application_frames"][std::to_string(markerFrame)] = number;
                frame = ++markerFrame;
            }
            continue;
        }
        if (!record.contains("index")) throw std::runtime_error("Missing block index at line " + std::to_string(lineNumber));
        const char* kind = record.contains("function") ? "function" : record.contains("meta") ? "meta" : nullptr;
        Event event;
        event.block = Id(record, "index");
        event.offset = static_cast<uint64_t>(offset);
        event.frame = capture->IsGles() ? (uint64_t(frame) <= warmupFrames ? 0u : static_cast<uint32_t>(uint64_t(frame) - warmupFrames)) : frame;
        if (kind) {
            const auto& call = record[kind];
            event.name = call.value("name", std::string(kind));
            if (event.name == "vkCreateAndroidSurfaceKHR") capture->android = true;
            event.thread = Id(call, "thread");
            const auto args = call.value("args", Json::object());
            if (event.name == "vkCreateDevice" && args.contains("pCreateInfo") && args["pCreateInfo"].is_object()) {
                const auto extensions = args["pCreateInfo"].value("ppEnabledExtensionNames", Json::array());
                if (extensions.is_array()) for (const auto& extension : extensions)
                    if (extension.is_string() && extension.get<std::string>().rfind("VK_ANDROID_", 0) == 0) capture->android = true;
            }
            event.commandBuffer = Id(args, "commandBuffer");
            if (event.name == "vkAllocateCommandBuffers" && args.value("pCommandBuffers", Json{}).is_array()) {
                const auto pool = Id(args.value("pAllocateInfo", Json::object()), "commandPool");
                for (const auto& cb : args["pCommandBuffers"]) if (cb.is_number_unsigned() || cb.is_number_integer()) commandPools[cb.get<uint64_t>()] = pool;
            }
            if (event.name == "vkFreeCommandBuffers" && args.value("pCommandBuffers", Json{}).is_array()) {
                for (const auto& cb : args["pCommandBuffers"]) if (cb.is_number_unsigned() || cb.is_number_integer()) {
                    const auto id = cb.get<uint64_t>(); recordings.erase(id); commandPools.erase(id); boundGraphics.erase(id); boundCompute.erase(id);
                }
            }
            if (event.name == "vkBeginCommandBuffer" || event.name == "vkResetCommandBuffer") {
                boundGraphics.erase(event.commandBuffer);
                boundCompute.erase(event.commandBuffer);
                auto& recording = recordings[event.commandBuffer];
                const auto generation = ++versions[event.commandBuffer];
                recording = {}; recording.generation = generation;
                if (event.name == "vkBeginCommandBuffer") recording.begin = event.block;
            }
            if (event.name == "vkResetCommandPool" || event.name == "vkDestroyCommandPool") {
                const auto pool = Id(args, "commandPool");
                for (const auto& [cb, owningPool] : commandPools) if (owningPool == pool) {
                    recordings.erase(cb); boundGraphics.erase(cb); boundCompute.erase(cb);
                }
            }
            auto& recording = recordings[event.commandBuffer];
            const bool renderBegin = event.name == "vkCmdBeginRenderPass" || event.name == "vkCmdBeginRenderPass2" ||
                event.name == "vkCmdBeginRenderPass2KHR" || event.name == "vkCmdBeginRendering" || event.name == "vkCmdBeginRenderingKHR";
            const bool renderEnd = event.name == "vkCmdEndRenderPass" || event.name == "vkCmdEndRenderPass2" ||
                event.name == "vkCmdEndRenderPass2KHR" || event.name == "vkCmdEndRendering" || event.name == "vkCmdEndRenderingKHR";
            if (renderBegin) {
                recording.currentScope = recording.scopes.size();
                recording.scopes.push_back({event.block});
            } else if (recording.currentScope != static_cast<size_t>(-1) &&
                (renderEnd || event.name.rfind("vkCmdNextSubpass", 0) == 0)) {
                recording.scopes[recording.currentScope].push_back(event.block);
                if (renderEnd) recording.currentScope = static_cast<size_t>(-1);
            }
            if (event.name == "vkCmdBindPipeline") {
                const auto point = args.value("pipelineBindPoint", Json{});
                const bool compute = (point.is_string() && point.get<std::string>().find("COMPUTE") != std::string::npos) || point == 1;
                (compute ? boundCompute : boundGraphics)[event.commandBuffer] = Id(args, "pipeline");
            }
            if (event.name == "vkCmdBindShadersEXT") { boundGraphics.erase(event.commandBuffer); boundCompute.erase(event.commandBuffer); }
            const bool draw = event.name.rfind("vkCmdDraw", 0) == 0;
            const bool dispatch = event.name.rfind("vkCmdDispatch", 0) == 0;
            event.draw = draw || dispatch;
            const auto result = call.value("return", Json{});
            const bool successful = !(result.is_string() && result.get<std::string>().rfind("VK_ERROR", 0) == 0) &&
                !(result.is_number_integer() && result.get<int64_t>() < 0);
            state.Observe(event, args, successful);
            if (event.draw) {
                const auto& bindings = dispatch ? boundCompute : boundGraphics;
                const auto it = bindings.find(event.commandBuffer);
                if (it != bindings.end()) event.pipeline = it->second;
                recording.commands.push_back({capture->events.size(), recording.currentScope, {}});
            }
            if (event.name == "vkCmdExecuteCommands" && args.contains("pCommandBuffers") && args["pCommandBuffers"].is_array()) {
                Recording::Command command{capture->events.size(), recording.currentScope, args["pCommandBuffers"].get<std::vector<uint64_t>>(), {}};
                for (const auto cb : command.secondary) command.versions.push_back(versions[cb]);
                recording.commands.push_back(std::move(command));
            }
            if (event.name == "vkQueueSubmit" || event.name == "vkQueueSubmit2" || event.name == "vkQueueSubmit2KHR") {
                std::function<void(uint64_t, std::vector<Invocation>, uint64_t, uint32_t)> execute;
                execute = [&](uint64_t cb, std::vector<Invocation> path, uint64_t call, uint32_t ordinal) {
                    const auto found = recordings.find(cb);
                    if (found == recordings.end() || !found->second.begin) {
                        capture->limitations.push_back("Submission " + std::to_string(event.block) + " references an unavailable/reset command buffer " + std::to_string(cb)); return;
                    }
                    if (path.size() >= 32 || std::any_of(path.begin(), path.end(), [&](const auto& context) { return context.commandBuffer == cb; }))
                        throw std::runtime_error("Invalid recursive secondary command-buffer invocation");
                    const bool primary = path.empty();
                    const auto& gen = found->second;
                    for (const auto& cmd : gen.commands) {
                        auto contexts = path;
                        Invocation context{cb, gen.begin, gen.generation, call, ordinal, {}};
                        if (cmd.scope < gen.scopes.size()) context.renderScope = gen.scopes[cmd.scope];
                        const auto& recorded = capture->events[cmd.event];
                        if (recorded.state) context.renderTargets = recorded.state->value("renderTargets", Json{});
                        contexts.push_back(std::move(context));
                        if (!cmd.secondary.empty()) {
                            for (size_t child = 0; child < cmd.secondary.size(); ++child) {
                                const auto secondary = cmd.secondary[child];
                                if (child >= cmd.versions.size() || versions[secondary] != cmd.versions[child]) {
                                    capture->limitations.push_back("Secondary recording changed after vkCmdExecuteCommands at block " + std::to_string(capture->events[cmd.event].block)); continue;
                                }
                                execute(secondary, contexts, capture->events[cmd.event].block, static_cast<uint32_t>(child));
                            }
                        } else {
                            Execution execution;
                            execution.event = cmd.event; execution.submit = event.block; execution.begin = gen.begin;
                            execution.generation = gen.generation; execution.frame = frame;
                            execution.invocations = std::move(contexts); execution.primary = primary;
                            for (const auto& invocation : execution.invocations) execution.invocationPath.push_back(invocation.commandBuffer);
                            if (cmd.scope < gen.scopes.size()) execution.renderScope = gen.scopes[cmd.scope];
                            state.Resolve(execution, recorded);
                            capture->executions.push_back(std::move(execution));
                        }
                    }
                };
                auto submits = args.value("pSubmits", Json::array());
                if (submits.is_object()) submits = Json::array({submits});
                if (submits.is_array()) for (const auto& submit : submits) {
                    const auto buffers = submit.value("pCommandBuffers", Json::array());
                    uint32_t ordinal = 0;
                    if (buffers.is_array()) for (const auto& cb : buffers) if (cb.is_number()) execute(cb.get<uint64_t>(), {}, 0, ordinal++);
                    for (const auto& info : submit.value("pCommandBufferInfos", Json::array())) execute(Id(info, "commandBuffer"), {}, 0, ordinal++);
                }
            }
            if (event.name == "vkCreateGraphicsPipelines" || event.name == "vkCreateComputePipelines") {
                const auto infos = args.value("pCreateInfos", Json::array());
                const auto handles = args.value("pPipelines", Json::array());
                if (infos.is_array() && handles.is_array()) {
                    for (size_t i = 0; i < std::min(infos.size(), handles.size()); ++i) {
                        if (!handles[i].is_number_unsigned() && !handles[i].is_number_integer()) continue;
                        auto stages = infos[i].value("pStages", Json::array());
                        if (infos[i].contains("stage")) stages = Json::array({infos[i]["stage"]});
                        for (const auto& stage : stages) {
                            capture->pipelines[handles[i].get<uint64_t>()].push_back({Id(stage, "module"),
                                Stage(stage.value("stage", Json{})), stage.value("pName", std::string("main")), stage.value("pSpecializationInfo", Json{})});
                        }
                    }
                }
            }
            if (event.name == "vkQueuePresentKHR" || IsGlFrameBoundary(event.name)) ++frame;
            if (capture->IsGlTrace()) {
                const char* api = capture->IsDesktopGl() ? "OpenGL" : "OpenGL ES";
                const auto returned = call.value("return", Json{});
                if ((event.name == "eglMakeCurrent" && returned == true) ||
                    (event.name == "CGLSetCurrentContext" && (returned == "kCGLNoError" || returned == 0))) {
                    glCurrentContexts[event.thread] = args.value("ctx", Json{}).dump();
                } else if (event.name == "wglMakeCurrent" || event.name == "wglMakeContextCurrentARB" ||
                           event.name == "wglMakeContextCurrentEXT") {
                    if (returned == true || returned == 1 || returned == "TRUE")
                        glCurrentContexts[event.thread] = args.value("hglrc", Json{}).dump();
                } else if (event.name == "glXMakeCurrent" || event.name == "glXMakeContextCurrent") {
                    if (returned == true || returned == 1)
                        glCurrentContexts[event.thread] = args.value("ctx", Json{}).dump();
                }
                const auto current = glCurrentContexts.find(event.thread);
                const auto context = current != glCurrentContexts.end() ? current->second : "unknown-thread-" + std::to_string(event.thread);
                if (context != glContext) {
                    glContext = context;
                    const auto& bindings = glContexts[glContext];
                    glFbo = bindings.fbo; glProgram = bindings.program; glMarker = bindings.marker;
                    glStateDirty = true;
                }
                if (event.name == "glBindFramebuffer") {
                    const auto target = Str(args, "target");
                    if (target == "GL_FRAMEBUFFER" || target == "GL_DRAW_FRAMEBUFFER" || args.value("target", Json{}) == 0x8D40 || args.value("target", Json{}) == 0x8CA9) {
                        const auto nextFbo = Id(args, "framebuffer");
                        if (nextFbo != glFbo) { glFbo = nextFbo; glStateDirty = true; }
                    }
                } else if (event.name == "glUseProgram") {
                    const auto nextProg = Id(args, "program");
                    if (nextProg != glProgram) { glProgram = nextProg; glStateDirty = true; }
                    if (glProgram && !capture->pipelineInfo.count(glProgram)) {
                        capture->pipelineInfo[glProgram] = {{"api", api}, {"program", glProgram}};
                        capture->objects[glProgram] = {"GLProgram", "Program " + std::to_string(glProgram), event.block, 0, {{"program", glProgram}}};
                        // Program identity is known; shader stages are not known until attachments are recorded.
                        capture->pipelines.try_emplace(glProgram);
                    }
                } else if (event.name == "glCreateShader" && call.contains("return")) {
                    const auto id = Id(call, "return");
                    const auto type = Str(args, "type", "GL_FRAGMENT_SHADER");
                    if (id) capture->objects[id] = {"GLShader", "Shader " + std::to_string(id) + " (" + type + ")", event.block, 0, {{"type", type}}};
                } else if (event.name == "glShaderSource") {
                    const auto id = Id(args, "shader");
                    auto& obj = capture->objects[id];
                    if (obj.type.empty()) { obj.type = "GLShader"; obj.name = "Shader " + std::to_string(id); obj.created = event.block; }
                    obj.createInfo["source"] = Str(args, "string", Str(args, "arg2"));
                } else if (event.name == "glAttachShader") {
                    const auto prog = Id(args, "program"), sh = Id(args, "shader");
                    if (prog && sh) {
                        const auto type = Str(capture->objects[sh].createInfo, "type");
                        const std::string stageName = type.find("VERTEX") != std::string::npos ? "VK_SHADER_STAGE_VERTEX_BIT" :
                            type.find("COMPUTE") != std::string::npos ? "VK_SHADER_STAGE_COMPUTE_BIT" : "VK_SHADER_STAGE_FRAGMENT_BIT";
                        auto& list = capture->pipelines[prog];
                        list.erase(std::remove_if(list.begin(), list.end(), [&](const ShaderStage& s) { return s.module == prog; }), list.end());
                        list.push_back({sh, stageName, "main", Json::object()});
                        capture->pipelineInfo[prog] = {{"api", api}, {"program", prog}};
                    }
                } else if (event.name == "glPushGroupMarkerEXT" || event.name == "glPushDebugGroupKHR" || event.name == "glPushDebugGroup") {
                    glMarker = Str(args, "marker", Str(args, "message"));
                    glStateDirty = true;
                }
                glContexts[glContext] = {glFbo, glProgram, glMarker};
                const bool glDraw = event.name.rfind("glDrawElements", 0) == 0 || event.name.rfind("glDrawArrays", 0) == 0 ||
                    event.name.rfind("glDrawRangeElements", 0) == 0 || event.name.rfind("glMultiDrawArrays", 0) == 0 ||
                    event.name.rfind("glMultiDrawElements", 0) == 0;
                const bool glDispatch = event.name.rfind("glDispatchCompute", 0) == 0;
                event.commandBuffer = glFbo;
                event.pipeline = glProgram;
                if (glStateDirty) {
                    glState = std::make_shared<const Json>(Json{{"dynamic", {{"framebuffer", glFbo}, {"program", glProgram}, {"marker", glMarker}, {"context", glContext}}}});
                    glStateDirty = false;
                }
                event.state = glState;
                if (glDraw || glDispatch) {
                    event.draw = true;
                    if (glDraw) event.drawCounts = CountGlesDraw(event.name, args);
                    event.label = "FBO " + std::to_string(glFbo) + " / Program " + std::to_string(glProgram) + (glMarker.empty() ? "" : " / " + glMarker);
                    if (glProgram) event.objects.push_back(glProgram);
                    Execution exec;
                    exec.event = capture->events.size();
                    exec.submit = event.frame;
                    exec.begin = glFbo + 1;
                    exec.generation = 1;
                    exec.frame = event.frame;
                    exec.renderScope = {glFbo, glFbo};
                    exec.invocations = {{glFbo, glFbo + 1, 1, 0, 0, {glFbo}}};
                    exec.primary = true;
                    exec.valid = false;
                    exec.unavailable = capture->IsDesktopGl() ? "Desktop glretrace supplies frame and draw previews." :
                        "GLES resources require owned device replay; static trace browsing does not contain GPU readbacks.";
                    exec.notes.push_back(std::string(api) + " draw call (FBO " + std::to_string(glFbo) + ", Program " + std::to_string(glProgram) + ")");
                    if (event.frame) capture->executions.push_back(std::move(exec));
                }
            }
        } else {
            event.name = record.contains("annotation") ? "Annotation" : "Capture metadata";
        }
        if (!capture->events.empty() && event.block <= capture->events.back().block)
            throw std::runtime_error("Non-increasing block index at line " + std::to_string(lineNumber));
        capture->events.push_back(std::move(event));
    }
    if (input.bad()) throw std::runtime_error("I/O failure reading capture");
    if (capture->events.empty()) throw std::runtime_error("Capture has no indexed events");
    capture->frames = capture->events.back().frame;
    if (capture->IsDesktopGl()) {
        // Calls after the final swap are normally application teardown.
        const auto lastFrame = std::max(1u, frame - 1);
        capture->frames = lastFrame;
        for (auto it = capture->events.rbegin(); it != capture->events.rend() && it->frame > lastFrame; ++it)
            it->frame = lastFrame;
        while (!capture->executions.empty() && capture->executions.back().frame > lastFrame)
            capture->executions.pop_back();
        capture->limitations.push_back("Desktop OpenGL replay provides frame and draw previews through glretrace. The call index describes recorded state.");
    } else if (capture->IsGles()) {
        capture->limitations.push_back("Bindings observed after recording starts do not reconstruct earlier context/resource contents. Mid-session apitrace slices are inspection-only without initial-state serialization.");
        capture->limitations.push_back("Program and framebuffer identity may be unknown before their first recorded bind; GL shader stages are shown only when shader attachments were recorded.");
    } else capture->limitations.push_back("Offline state describes recorded bindings and CPU descriptor values at submission. Cross-queue writes, aliasing, and device-address resource contents require replay validation.");
    if (std::any_of(capture->events.begin(), capture->events.end(), [](const auto& event) { return event.name == "vkCmdBindShadersEXT" || event.name == "vkCreateShadersEXT"; }))
        capture->limitations.push_back("Shader-object state and replacement identities are unavailable; raw calls remain inspectable.");
    return capture;
}
} // namespace gfx
