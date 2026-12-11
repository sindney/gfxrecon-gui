#include "replay/gles_replay.h"
#include "shaders/gles_source_cache.h"
#include "core/artifacts.h"
#include "core/gles_capability.h"
#include "core/image_io.h"
#include "core/log.h"
#include "analysis/image_details.h"
#include "analysis/image_display.h"
#include <fstream>
#include <limits>
#include <cstdio>
#include <set>
#include <algorithm>
#include <optional>
#include <string_view>
#include "platform/device_lock.h"

namespace gfx {
namespace {
struct DiagnosticUnavailable : std::runtime_error { using std::runtime_error::runtime_error; };

void CheckReplayPackage(const std::string& package) {
    if (package.empty() || package.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._") != std::string::npos)
        throw std::runtime_error("usage: A valid debuggable replay package is required");
}
std::string ResolveGlesReplayPackage(const Capture& capture, const AdbConnection& adb,
                                    const std::optional<std::string>& packageOverride) {
    if (packageOverride) return *packageOverride;
    const auto captured = capture.header.value("replay_package", std::string{});
    if (!captured.empty()) return captured;

    const std::string owned = "com.lunarg.gfxreconstruct.replay";
    const auto access = adb.Run({"shell", AndroidCommand({"run-as", owned, "id"})}, {}, {}, false,
                                std::chrono::seconds(10));
    if (access.cancelled) throw std::runtime_error("cancelled: Android GLES replay was cancelled");
    if (!access.Success() || access.output.find("uid=") == std::string::npos)
        throw std::runtime_error("replay_package_unavailable: Install Inspector's bundled debuggable "
                                 "replay-debug.apk on the selected device, or pass --package with a debuggable app in the CLI. "
                                 + access.output);
    return owned;
}
std::string RecoverRunsScript(const std::string& root) {
    return "set -e; mkdir -p " + QuoteAndroidArgument(root + "/runs") +
        "; for replay_run in " + QuoteAndroidArgument(root + "/runs") + "/*; do test -d \"$replay_run\" || continue; "
        "replay_name=${replay_run##*/}; case \"$replay_name\" in ''|*[!0-9a-f]*) continue;; esac; "
        "if test -f \"$replay_run/pid\"; then replay_pid=$(cat \"$replay_run/pid\"); case \"$replay_pid\" in ''|*[!0-9]*) ;; *) "
        "if test \"$(readlink /proc/$replay_pid/exe 2>/dev/null)\" = \"$replay_run/runner\"; then kill -KILL \"$replay_pid\" 2>/dev/null || true; fi;; esac; fi; "
        "rm -rf \"$replay_run\"; done";
}
std::string StopSessionsScript(const std::string& root) {
    return "for replay_session in " + QuoteAndroidArgument(root+"/sessions") + "/*; do test -d \"$replay_session\" || continue; "
        "replay_name=${replay_session##*/}; case \"$replay_name\" in ''|*[!0-9a-f]*) continue;; esac; "
        "if test -f \"$replay_session/pid\"; then replay_pid=$(cat \"$replay_session/pid\"); case \"$replay_pid\" in ''|*[!0-9]*) ;; *) "
        "if test \"$(readlink /proc/$replay_pid/exe 2>/dev/null)\" = \"$replay_session/runner\"; then kill -KILL \"$replay_pid\" 2>/dev/null || true; fi;; esac; fi; "
        "rm -rf \"$replay_session\"; done; ";
}
uint64_t CallNumber(const Capture& capture, size_t event) {
    const auto record = capture.ReadEvent(event);
    const auto& call = record.at("function").at("call_no");
    if (!call.is_number_unsigned() && !(call.is_number_integer() && call.get<int64_t>() >= 0))
        throw std::runtime_error("invalid_capture: Event has no valid apitrace call number");
    return call.get<uint64_t>();
}
void CheckInitialState(const Capture& capture, uint64_t selectedCall) {
    const auto replay = capture.header.value("replay", Json::object());
    if (replay.value("indexed_window", false) && replay.value("initial_state", std::string{}) == "complete_history_baseline" &&
        !capture.fingerprint.empty() && replay.value("verified_trace_sha256", std::string{}) == capture.fingerprint &&
        selectedCall >= replay.value("first_call", UINT64_MAX) && selectedCall <= replay.value("last_call", uint64_t{0})) return;
    bool created = false, current = false;
    for (size_t i = 0; i < capture.events.size(); ++i) {
        const auto& event = capture.events[i];
        if (event.name != "eglCreateContext" && event.name != "eglMakeCurrent") continue;
        if (CallNumber(capture, i) > selectedCall) break;
        const auto call = capture.ReadEvent(i).at("function");
        const auto result = call.value("return", Json{});
        if (event.name == "eglCreateContext" && !result.is_null() && result != 0) created = true;
        if (event.name == "eglMakeCurrent" && result == true) current = true;
    }
    if (!created || !current)
        throw std::runtime_error("missing_initial_state: This on-demand apitrace slice does not contain the EGL context and GL resources created before recording. "
            "It can be browsed, but cannot replay a frame or draw. A new capture with initial-state serialization is required; screenshots are not replay output.");
}
}
GlesReplaySelection SelectGlesReplay(const Capture& capture, uint32_t frame, int execution) {
    if (!capture.IsGlTrace()) throw std::runtime_error("unsupported_capture: Replay requires an OpenGL apitrace");
    if (execution >= 0) {
        const auto& draw = capture.executions.at(static_cast<size_t>(execution));
        return {CallNumber(capture, draw.event), draw.frame, true};
    }
    if (!frame || frame > capture.frames) throw std::runtime_error("usage: Invalid OpenGL frame selection");
    for (size_t i = 0; i < capture.events.size(); ++i)
        if (capture.events[i].frame == frame && IsGlFrameBoundary(capture.events[i].name))
            return {CallNumber(capture, i), frame, false};
    throw std::runtime_error("incomplete_frame: The selected frame has no recorded swap boundary");
}
std::filesystem::path FindGlRetrace(const std::string& apitrace) {
    const auto executable = FindExecutablePath(apitrace);
    if (executable.empty()) return {};
    auto path = std::filesystem::u8path(executable).parent_path();
#ifdef _WIN32
    path /= "glretrace.exe";
#else
    path /= "glretrace";
#endif
    return std::filesystem::u8path(FindExecutablePath(path.u8string()));
}
namespace {
constexpr const char* DiagnosticModes[]{"original","solid","wire","depth","uv","outline"};
GlesReplayResult ComposeDiagnostic(const GlesReplayResult& baseline, GlesReplayResult result,
    uint64_t call, int mode, int subdraw, std::chrono::steady_clock::time_point started) {
    const auto report=result.pipeline.at("diagnostic");const auto original=LoadImage(baseline.image),mask=LoadImage(result.image);
    if(original.width!=mask.width||original.height!=mask.height)throw DiagnosticUnavailable("Original and diagnostic attachment extents differ");
    const auto key=Sha256Text(Sha256File(baseline.image)+Sha256File(result.image)+std::to_string(mode)+"gles-overlay-v1");
    const auto directory=result.diagnostics.parent_path();const auto overlayFile=directory/("overlay-"+key+".png"),compositeFile=directory/("composite-"+key+".png");
    Image overlay{mask.width,mask.height,std::vector<uint8_t>(mask.rgba.size())},composite{original.width,original.height,std::vector<uint8_t>(original.rgba.size())};
    const auto primary=std::find_if(baseline.resources.begin(),baseline.resources.end(),[&](const auto& artifact){return artifact.file==baseline.image;});
    const auto format=baseline.depthPreview||primary==baseline.resources.end()?std::string{}:ImageDisplayFormat(primary->metadata);const auto encoding=SourceEncodingForImage(format);const ImageDisplayRange range;
    const auto covered=[&](int x,int y){if(x<0||y<0||x>=int(mask.width)||y>=int(mask.height))return false;const auto at=(size_t(y)*mask.width+x)*4;return mask.rgba[at]||mask.rgba[at+1]||mask.rgba[at+2];};
    for(uint32_t y=0;y<mask.height;++y)for(uint32_t x=0;x<mask.width;++x){const auto at=(size_t(y)*mask.width+x)*4;bool visible=covered(x,y);uint8_t r=70,g=175,b=235,alpha=210;
        if(mode==2){r=255;g=225;b=70;alpha=255;}
        if(mode==3){r=mask.rgba[at]>mask.rgba[at+1]?255:0;g=r?0:255;b=0;alpha=210;}
        if(mode==4){r=EncodeImageColor(mask.rgba[at]/255.f,ImageSourceEncoding::Srgb);g=EncodeImageColor(mask.rgba[at+1]/255.f,ImageSourceEncoding::Srgb);b=EncodeImageColor(mask.rgba[at+2]/255.f,ImageSourceEncoding::Srgb);alpha=220;}
        if(mode==5){visible=visible&&(!covered(int(x)-1,y)||!covered(int(x)+1,y)||!covered(x,int(y)-1)||!covered(x,int(y)+1));r=255;g=145;b=25;alpha=255;}
        if(!visible)alpha=0;overlay.rgba[at]=r;overlay.rgba[at+1]=g;overlay.rgba[at+2]=b;overlay.rgba[at+3]=alpha;
        const uint8_t color[]{r,g,b};for(int channel=0;channel<3;++channel){const auto base=range.MapColor(original.rgba[at+channel],encoding,true);composite.rgba[at+channel]=uint8_t((unsigned(base)*(255-alpha)+unsigned(color[channel])*alpha+127)/255);}composite.rgba[at+3]=255;
    }
    auto publish=[&](const std::filesystem::path& path,const Image& image){
        // The cache directory and published name already contain hashes.
        const auto temporary = path.parent_path() / ("image-" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".tmp");
        WritePng(temporary,image);
        std::error_code error;std::filesystem::rename(temporary,path,error);if(error){if(!std::filesystem::is_regular_file(path)||Sha256File(path)!=Sha256File(temporary)){std::filesystem::remove(temporary);throw std::runtime_error("diagnostic_failed: Could not atomically publish diagnostic view");}std::filesystem::remove(temporary);}
    };
    publish(overlayFile,overlay);publish(compositeFile,composite);result.image=compositeFile;result.resources=baseline.resources;result.pipeline=baseline.pipeline;result.pipeline["diagnostic"]=report;
    result.pipeline["diagnostic"]["overlay_file"]=overlayFile.u8string();result.pipeline["diagnostic"]["original_image"]=baseline.image.u8string();
    for(auto& artifact:result.resources)if(artifact.metadata.value("category",std::string{})=="output"){
        const auto dimensions=artifact.metadata.value("dimensions",Json::array());if(dimensions.size()>=2&&dimensions[0]==mask.width&&dimensions[1]==mask.height){artifact.metadata["overlayFile"]=overlayFile.u8string();artifact.metadata["diagnosticMode"]=mode;}
    }
    result.cacheHit=result.cacheHit&&baseline.cacheHit;result.unavailable=baseline.unavailable;result.timings["diagnostic_runner_total_ms"]=result.timings.value("total_ms",0.0);result.timings["original_reference_total_ms"]=baseline.timings.value("total_ms",0.0);
    result.timings["total_ms"]=result.timings["diagnostic_view_total_ms"]=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-started).count();
    AtomicJson(directory/"diagnostic-view.json",{{"schema","gfx-gles-diagnostic-view/1"},{"call",call},{"subdraw",subdraw},{"original_image",baseline.image.u8string()},{"composite",compositeFile.u8string()},{"overlay",overlayFile.u8string()},{"diagnostic",report}});return result;
}
}
static GlesReplayResult RunGlesTrace(const Capture& capture, const GlesReplaySelection& selection,
                                    const std::filesystem::path& retrace, const std::filesystem::path& cache,
                                    const std::atomic_bool* cancel, int diagnostic, const Json* shaderOverride = nullptr) {
    if (capture.IsGles()) CheckInitialState(capture, selection.call);
    if (selection.call > std::numeric_limits<unsigned>::max())
        throw std::runtime_error("unsupported_capture: apitrace replay call number exceeds supported range");
    if (!std::filesystem::is_regular_file(retrace))
        throw std::runtime_error("missing_tool: Configure glretrace next to the pinned apitrace tool");
    const auto traceHash = Sha256File(capture.source, cancel);
    if (!capture.fingerprint.empty() && traceHash != capture.fingerprint)
        throw std::runtime_error("capture_changed: The trace changed after import; reopen it before replay");
    const auto toolHash = Sha256File(retrace, cancel);
    const bool inspectDraw = capture.IsDesktopGl() && selection.draw;
    Json identity{{"schema", inspectDraw ? 3 : 1}, {"trace_sha256", traceHash}, {"tool_sha256", toolHash},
                  {"call", selection.call}, {"draw", selection.draw}};
    if (inspectDraw) identity["diagnostic"] = diagnostic;
    if (shaderOverride) identity["shader_override_sha256"] = Sha256Text(shaderOverride->dump());
    const auto directory = cache / (std::string(capture.IsDesktopGl() ? "opengl-" : "gles-") + Sha256Text(identity.dump()));
    const auto marker = directory / "replay.json", image = directory / "output.png", log = directory / "replay.log";
    if (std::filesystem::is_regular_file(marker)) {
        try {
            std::ifstream input(marker);
            const auto metadata = Json::parse(input);
            if (metadata.at("identity") == identity) {
                GlesReplayResult result;
                const auto inspection = metadata.value("inspection", std::string{});
                if (!inspection.empty()) {
                    if (!inspectDraw || inspection.rfind("run-", 0) != 0 || inspection.size() <= 4 ||
                        inspection.find_first_not_of("0123456789", 4) != std::string::npos)
                        throw std::runtime_error("Invalid cached OpenGL inspection directory");
                    const auto run = directory / inspection;
                    if (metadata.at("inspection_sha256") != Sha256File(run / "inspection.json", cancel) ||
                        metadata.at("pipeline_sha256") != Sha256File(run / "pipeline.json", cancel))
                        throw std::runtime_error("Cached OpenGL inspection metadata changed");
                    result = ReadGlesInspection(run, selection.call, true);
                } else result.diagnostics = log;
                if (metadata.contains("image_sha256")) {
                    if (metadata["image_sha256"] != Sha256File(image, cancel))
                        throw std::runtime_error("Cached OpenGL snapshot changed");
                    LoadImage(image);
                    if (result.image.empty()) result.image = image;
                }
                if (result.image.empty() && result.pipeline.empty())
                    throw std::runtime_error("Cached OpenGL replay contains no selected-call readback");
                result.cacheHit = true;
                result.depthPreview = metadata.value("depth_preview", false);
                return result;
            }
        } catch (...) { if (cancel && cancel->load()) throw; }
    }
    std::filesystem::create_directories(directory);
    const auto run = directory / ("run-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directory(run);
    ProcessRequest request{retrace.u8string(), {"--headless", "-S", std::to_string(selection.call),
                                               "-s", (run / "snapshot-").u8string(), capture.source.u8string()}};
#ifdef __APPLE__
    if (capture.IsDesktopGl()) request.arguments.insert(request.arguments.begin(), "--singlethread");
#endif
    if (inspectDraw) {
        request.workingDirectory = std::filesystem::absolute(run).u8string();
        request.arguments[request.arguments.size() - 2] = "snapshot-";
        request.arguments.back() = std::filesystem::absolute(capture.source).u8string();
        request.environment["GFXRECON_GL_INSPECTION_DIR"] = ".";
        request.environment["GFXRECON_GL_INSPECTION_CALL"] = std::to_string(selection.call);
        request.environment["GFXRECON_GL_DIAGNOSTIC"] = DiagnosticModes[diagnostic];
        request.environment["GFXRECON_GL_SHADER_OVERRIDE"] = shaderOverride ? "shader-override.json" : "";
        if (shaderOverride) AtomicJson(run / "shader-override.json", *shaderOverride);
    }
    request.timeout = std::chrono::seconds(180);
    const auto process = RunProcess(request, cancel);
    { std::ofstream out(log, std::ios::binary); out << process.output; }
    if (process.cancelled) throw std::runtime_error("cancelled: OpenGL replay cancelled");
    if (process.timedOut) throw std::runtime_error("timeout: OpenGL replay exceeded 180 seconds; see " + log.u8string());
    if (!process.Success() || process.output.find("no current context") != std::string::npos ||
        process.output.find("ignoring call to unavailable function") != std::string::npos)
        throw std::runtime_error("replay_failed: glretrace could not replay the selected call; see " + log.u8string() + "\n" + process.output.substr(0, 2000));
    GlesReplayResult result;
    result.diagnostics = log;
    Json metadata{{"identity", identity}};
    if (inspectDraw && std::filesystem::is_regular_file(run / "inspection.json")) {
        std::filesystem::copy_file(log, run / "replay.log", std::filesystem::copy_options::overwrite_existing);
        result = ReadGlesInspection(run, selection.call, true);
        metadata["inspection"] = run.filename().u8string();
        metadata["inspection_sha256"] = Sha256File(run / "inspection.json", cancel);
        metadata["pipeline_sha256"] = Sha256File(run / "pipeline.json", cancel);
    }
    if (shaderOverride && !result.pipeline.value("shader_override",Json::object()).value("success",false))
        return result;
    if (result.image.empty()) {
        std::filesystem::path snapshot;
        for (const auto& file : std::filesystem::directory_iterator(run)) {
            if (file.path().extension() != ".png" || file.path().filename().u8string().rfind("snapshot-", 0) != 0)
                continue;
            if (!snapshot.empty()) throw std::runtime_error("replay_failed: Expected one selected-call snapshot");
            snapshot = file.path();
        }
        if (!snapshot.empty()) {
            LoadImage(snapshot);
            const auto stem = snapshot.stem().u8string();
            result.depthPreview = selection.draw && stem.size() >= 2 && stem.compare(stem.size()-2, 2, "-z") == 0;
            std::filesystem::copy_file(snapshot, image, std::filesystem::copy_options::overwrite_existing);
            metadata["image_sha256"] = Sha256File(image, cancel);
            result.image = image;
        } else if (result.pipeline.empty()) {
            throw std::runtime_error("replay_failed: glretrace produced no selected-call snapshot; see " + log.u8string());
        }
    }
    if (Sha256File(capture.source, cancel) != traceHash) throw std::runtime_error("capture_changed: Trace changed during replay");
    metadata["depth_preview"] = result.depthPreview;
    AtomicJson(marker, metadata);
    return result;
}
GlesReplayResult ReplayGlesTrace(const Capture& capture, const GlesReplaySelection& selection,
                               const std::filesystem::path& retrace, const std::filesystem::path& cache,
                               const std::atomic_bool* cancel, int diagnostic, bool allowDiagnosticFallback) {
    if (!diagnostic) return RunGlesTrace(capture, selection, retrace, cache, cancel, 0);
    if (diagnostic < 0 || diagnostic >= int(std::size(DiagnosticModes)) || !capture.IsDesktopGl() || !selection.draw)
        throw std::runtime_error("usage: Desktop OpenGL diagnostics require a selected draw and valid display mode");
    const auto started = std::chrono::steady_clock::now();
    auto baseline = RunGlesTrace(capture, selection, retrace, cache, cancel, 0);
    const auto unavailable = [&](std::string reason) -> GlesReplayResult {
        if (reason.empty()) reason = "This draw does not support the selected visualization.";
        if (!allowDiagnosticFallback) throw DiagnosticUnavailable("diagnostic_unavailable: " + reason);
        baseline.diagnosticUnavailable = std::move(reason);
        return std::move(baseline);
    };
    const auto capability = baseline.pipeline.value("diagnostic_capabilities", Json::object());
    const auto modes = capability.value("modes", Json::array());
    if (std::find(modes.begin(), modes.end(), Json(diagnostic)) == modes.end())
        return unavailable(capability.value(diagnostic == 4 ? "uv_unavailable" : "unavailable",
            std::string("Configure the diagnostic-capable Inspector glretrace")));
    if (baseline.image.empty()) return unavailable("This draw has no original color or depth preview for the diagnostic overlay");
    GlesReplayResult result;
    try {
        result = RunGlesTrace(capture, selection, retrace, cache, cancel, diagnostic);
    } catch (const std::exception& error) {
        if (cancel && cancel->load()) throw;
        return unavailable(error.what());
    }
    const auto report = result.pipeline.value("diagnostic", Json::object());
    if (!report.value("available", false) || result.image.empty())
        return unavailable(report.value("unavailable", std::string("The desktop retracer produced no diagnostic mask")));
    try { return ComposeDiagnostic(baseline, std::move(result), selection.call, diagnostic, -1, started); }
    catch (const DiagnosticUnavailable& error) { return unavailable(error.what()); }
}
GlesReplayResult ReplayOpenGlShaderOverride(const Capture& capture, const GlesReplaySelection& selection,
                                          const std::filesystem::path& retrace, const std::filesystem::path& cache,
                                          const Json& shaderOverride, const std::atomic_bool* cancel) {
    if (!capture.IsDesktopGl() || !selection.draw || !shaderOverride.is_object() ||
        shaderOverride.value("schema",Json{}) != "gfx-gl-shader-override/1" ||
        shaderOverride.dump().size() > 4*1024*1024)
        throw std::invalid_argument("Shader override requires a selected OpenGL draw and a gfx-gl-shader-override/1 request of up to 4 MiB");
    for (const auto* key : {"call","trace_program","share_group","link_call"}) {
        const auto value = shaderOverride.value(key,Json{});
        if (!value.is_number_unsigned() || (std::string_view(key) != "call" && value == 0))
            throw std::invalid_argument(std::string("Shader override requires a valid ") + key + " from pipeline_state");
    }
    if (shaderOverride.at("call") != selection.call)
        throw std::invalid_argument("Shader override call differs from the selected execution's native call");
    if (shaderOverride.contains("compile_only") && !shaderOverride.at("compile_only").is_boolean())
        throw std::invalid_argument("Shader override compile_only must be a boolean");
    const auto stages = shaderOverride.value("stages",Json{});
    if (!stages.is_object() || stages.empty()) throw std::invalid_argument("Shader override requires edited GLSL in stages");
    for (auto entry = stages.begin(); entry != stages.end(); ++entry) {
        if ((entry.key() != "vertex" && entry.key() != "fragment") ||
            !entry.value().is_string() || entry.value().get_ref<const std::string&>().empty())
            throw std::invalid_argument("Shader override stages must contain nonempty vertex or fragment GLSL strings");
    }

    auto result = RunGlesTrace(capture,selection,retrace,cache,cancel,0,&shaderOverride);
    const auto report = result.pipeline.value("shader_override",Json::object());
    if (report.value("success",false)) {
        const bool compileOnly = shaderOverride.value("compile_only",false);
        if (report.value("compile_only",!compileOnly) != compileOnly ||
            report.value("applied",compileOnly) == compileOnly ||
            result.pipeline.contains("effective_program") == compileOnly)
            throw std::runtime_error("invalid_readback: The desktop OpenGL shader override result does not match its requested action");
    }
    return result;
}
GlesReplayResult ReadGlesInspection(const std::filesystem::path& directory, uint64_t call, bool desktop) {
    std::ifstream input(directory/"inspection.json");
    if(!input)throw std::runtime_error("no_readback: Runner produced no inspection for selected native call "+std::to_string(call));
    const auto manifest=Json::parse(input);
    if(manifest.value("schema",std::string{})!="gfx-gles-inspection/1"||manifest.at("call").get<uint64_t>()!=call||
       (desktop&&manifest.value("api",std::string{})!="opengl"))
        throw std::runtime_error("invalid_readback: GLES inspection does not belong to the selected native call");
    GlesReplayResult result;result.diagnostics=directory/"replay.log";result.unavailable=manifest.value("unavailable",Json::array());
    result.imageView=manifest.value("image_view",Json::object());
    if(!result.imageView.empty()&&(result.imageView.value("schema",std::string{})!="gfx-gles-image-view/1"||result.imageView.value("call",uint64_t{0})!=call))
        throw std::runtime_error("invalid_readback: GLES texture view belongs to another native call");
    const auto primary=manifest.value("primary",std::string{});
    std::set<std::string> names;
    for(auto metadata:manifest.at("resources")) {
        const auto name=metadata.at("file").get<std::string>();
        const auto file=std::filesystem::u8path(name);
        if(name.empty()||name=="."||name==".."||name.find('\0')!=std::string::npos||name.find_first_of("/\\:\r\n")!=std::string::npos||file.extension()!=(desktop?".png":".bmp")||!names.insert(name).second)
            throw std::runtime_error("invalid_readback: Invalid or duplicate GLES resource filename");
        const auto image=LoadImage(directory/file);const auto dimensions=metadata.at("dimensions");
        if(dimensions.size()!=2||image.width!=dimensions.at(0).get<uint32_t>()||image.height!=dimensions.at(1).get<uint32_t>())
            throw std::runtime_error("invalid_readback: GLES resource extent does not match its image");
        if(metadata.value("aspect",std::string{})=="DEPTH"&&metadata.contains("readback_format")){
            const auto depth=directory/std::filesystem::u8path(name+".depth.bin");
            if(!std::filesystem::is_regular_file(depth)||std::filesystem::file_size(depth)!=uint64_t(image.width)*image.height*sizeof(float))
                throw std::runtime_error("invalid_readback: Missing or truncated full-precision GLES depth samples");
        }
        if(metadata.value("category",std::string{})=="output"&&metadata.value("aspect",std::string{})=="COLOR"&&metadata.value("framebuffer",UINT64_MAX)==0)
            metadata["display_encoding"]="srgb";
        result.resources.push_back({directory/file,std::filesystem::file_size(directory/file),metadata.value("category",std::string{})=="input"?"Texture":"Render target",metadata});
        if(name==primary){
            result.image=directory/file;
            if(desktop)result.depthPreview=metadata.value("aspect",std::string{})=="DEPTH";
        }
    }
    if(!primary.empty()&&result.image.empty())throw std::runtime_error("invalid_readback: GLES primary output is not a listed resource");
    if(!result.imageView.empty()){
        const auto selected=std::find_if(result.resources.begin(),result.resources.end(),[&](const auto& resource){return resource.file==result.image;});
        if(selected==result.resources.end())throw std::runtime_error("invalid_readback: Requested GLES texture view has no primary resource");
        const auto& metadata=selected->metadata;const auto& view=result.imageView;
        if(metadata.value("category",std::string{})!="input"||metadata.value("uniform",std::string{})!=view.value("uniform",std::string{})||
            metadata.value("imageId",uint64_t{0})!=view.at("image_id").get<uint64_t>()||metadata.value("textureTarget",uint64_t{0})!=view.at("target").get<uint64_t>()||
            metadata.value("binding",uint64_t{0})!=view.at("binding").get<uint64_t>()||metadata.value("mipLevel",uint64_t{0})!=view.at("mip").get<uint64_t>()||
            metadata.value("arrayLayer",uint64_t{0})!=view.at("layer").get<uint64_t>()||metadata.value("cubeFace",uint64_t{0})!=view.at("face").get<uint64_t>()||metadata.value("depth",uint64_t{0})!=view.at("slice").get<uint64_t>())
            throw std::runtime_error("invalid_readback: GLES primary texture metadata does not match its requested subresource");
        const auto extents=metadata.value("mipExtents",Json::object());const auto level=std::to_string(view.at("mip").get<uint64_t>());
        if(!extents.contains(level)||extents.at(level).size()!=3||metadata.at("dimensions").at(0)!=extents.at(level).at(0)||metadata.at("dimensions").at(1)!=extents.at(level).at(1))
            throw std::runtime_error("invalid_readback: GLES texture view dimensions do not match the allocated mip");
    }
    const auto state=directory/"pipeline.json";
    if(desktop&&!std::filesystem::is_regular_file(state))
        throw std::runtime_error("invalid_readback: OpenGL inspection did not include selected-call state");
    if(std::filesystem::is_regular_file(state)){
        if(std::filesystem::file_size(state)>64ull*1024*1024)throw std::runtime_error("invalid_readback: GLES pipeline state exceeds its metadata budget");
        std::ifstream file(state);result.pipeline=Json::parse(file);
        if(result.pipeline.value("schema",std::string{})!="gfx-gles-state/1"||result.pipeline.value("api",std::string{})!=(desktop?"opengl":"gles")||result.pipeline.at("call").get<uint64_t>()!=call||
            !result.pipeline.at("program").is_object()||!result.pipeline.at("program").at("stages").is_array()||result.pipeline.at("draw").at("native_call").get<uint64_t>()!=call)
            throw std::runtime_error("invalid_readback: GLES pipeline state belongs to another native call");
        const auto& binding=result.pipeline.at("program");
        if(binding.value("binding_kind",std::string{})=="program_pipeline"){
            if(binding.value("replay_program",uint64_t{0})!=0||binding.at("replay_pipeline")!=result.pipeline.at("program_pipeline_binding")||!binding.at("executables").is_object()||!binding.at("stage_programs").is_object())
                throw std::runtime_error("invalid_readback: Separate GLES pipeline binding is inconsistent");
            for(auto stage=binding.at("stage_programs").begin();stage!=binding.at("stage_programs").end();++stage){
                const auto key=stage.value().get<std::string>();if(!binding.at("executables").contains(key))throw std::runtime_error("invalid_readback: Separate GLES stage has no executable");
                const auto& executable=binding.at("executables").at(key);
                if(!executable.at("stages").is_array()||std::to_string(executable.at("replay_program").get<uint64_t>())!=key||executable.at("share_group")!=binding.at("share_group")||executable.at("trace_context")!=binding.at("trace_context"))
                    throw std::runtime_error("invalid_readback: Separate GLES stage executable crossed its context/share group");
            }
        }
        result.subdraws=result.pipeline.value("subdraws",Json::object());
        if(!result.subdraws.empty()){
            const auto& draws=result.subdraws;const auto selected=draws.value("selected",-1);
            if(draws.value("schema",std::string{})!="gfx-gles-subdraws/1"||draws.value("call",uint64_t{0})!=call||selected< -1||
                (selected>=0&&(!draws.value("known",false)||uint64_t(selected)>=draws.value("count",uint64_t{0}))))
                throw std::runtime_error("invalid_readback: GLES subdraw metadata does not match the native event/ordinal");
            if(draws.value("known",false)&&(draws.value("count",int64_t{-1})<0||draws.value("count",uint64_t{0})>65536||!draws.at("parameters").is_array()||draws.at("parameters").size()!=draws.at("count").get<size_t>()))
                throw std::runtime_error("invalid_readback: GLES command table does not cover its declared actual count");
        }
        if(result.pipeline.contains("effective_program")){
            const auto& effective=result.pipeline.at("effective_program");const auto& captured=result.pipeline.at("program");
            const auto report=result.pipeline.value("shader_override",Json::object());
            if(!effective.is_object()||!effective.at("stages").is_array()||!report.value("success",false)||report.value("compile_only",false)||effective.at("replay_program")!=report.at("replacement_replay_program"))
                throw std::runtime_error("invalid_readback: Effective GLES executable does not match the applied source override");
            for(const auto* key:{"trace_program","share_group",desktop?"link_call":"generation"})if(effective.at(key)!=captured.at(key))
                throw std::runtime_error("invalid_readback: Effective executable belongs to another captured program generation");
        }
        uint64_t bytes=0;
        for(const auto& metadata:result.pipeline.value("buffers",Json::array())){
            const auto name=metadata.at("file").get<std::string>();const auto file=std::filesystem::u8path(name);
            if(name.rfind("buffer-",0)!=0||name.find('\0')!=std::string::npos||name.find_first_of("/\\:\r\n")!=std::string::npos||file.extension()!=".bin"||!names.insert(name).second)
                throw std::runtime_error("invalid_readback: Invalid GLES buffer resource filename");
            const auto size=std::filesystem::file_size(directory/file);bytes+=size;
            if(size!=metadata.at("bytes").get<uint64_t>()||bytes>64ull*1024*1024)throw std::runtime_error("invalid_readback: GLES buffer bytes do not match bounded metadata");
            result.resources.push_back({directory/file,size,metadata.value("role",std::string("Buffer")),metadata});
        }
    }
    return result;
}
static GlesReplayResult RunGlesAndroid(const Capture& capture, const GlesReplaySelection& selection,
                                      const AdbConnection& adb, const std::string& package,
                                      const std::filesystem::path& runner, const std::filesystem::path& cache,
                                      const GlesReplayOptions& options) {
    const auto started = std::chrono::steady_clock::now();
    auto checkpoint = started;
    Json timings = Json::object();
    const auto phase = [&](const char* name) { const auto current=std::chrono::steady_clock::now();
        timings[name]=std::chrono::duration<double,std::milli>(current-checkpoint).count();checkpoint=current; };
    CheckInitialState(capture, selection.call);
    CheckReplayPackage(package);
    if(!options.shaderOverride.empty()){
        const auto& request=options.shaderOverride;
        if(!selection.draw||request.value("schema",std::string{})!="gfx-gles-shader-override/1"||request.value("call",uint64_t{0})!=selection.call||
            !request.contains("stages")||!request.at("stages").is_object()||request.at("stages").empty()||request.dump().size()>4*1024*1024)
            throw std::runtime_error("shader_override: Invalid or oversized selected-call GLES source override");
        for(const auto* key:{"trace_program","share_group","generation"})
            if(!request.contains(key)||!request.at(key).is_number_integer()||request.at(key).get<int64_t>()<=0)
                throw std::runtime_error("shader_override: A source override requires a recorded program/share-group generation identity");
        if(request.contains("compile_only")&&!request.at("compile_only").is_boolean())throw std::runtime_error("shader_override: compile_only must be a boolean");
        for(auto it=request.at("stages").begin();it!=request.at("stages").end();++it)
            if((it.key()!="vertex"&&it.key()!="fragment")||!it.value().is_string()||it.value().get_ref<const std::string&>().empty())
                throw std::runtime_error("shader_override: Only nonempty retained vertex/fragment GLSL overrides are supported");
    }
    if(options.postVs&&!selection.draw)throw std::runtime_error("usage: GLES post-VS readback requires a selected draw execution");
    if(options.stageProbe&&!selection.draw)throw std::runtime_error("usage: GLES stage probing requires a selected draw execution");
    if(options.diagnostic<0||options.diagnostic>5||(options.diagnostic&&(!selection.draw||!options.imageView.empty()||options.stageProbe)))throw std::runtime_error("usage: GLES diagnostics require a selected draw and cannot combine with a subresource/stage probe");
    if(options.subdraw< -1||options.subdraw>65535||(options.subdraw>=0&&!selection.draw))throw std::runtime_error("usage: GLES subdraw selection requires a draw and an ordinal in 0..65535");
    if(!options.imageView.empty()){
        const auto& view=options.imageView;
        if(!selection.draw||options.postVs||view.value("schema",std::string{})!="gfx-gles-image-view/1"||view.value("call",uint64_t{0})!=selection.call||view.value("category",std::string{})!="input"||view.dump().size()>8192)
            throw std::runtime_error("image_view: Invalid selected-call input texture view request");
        for(const auto* key:{"image_id","target","binding","mip","layer","face","slice"})
            if(!view.contains(key)||!view.at(key).is_number_integer()||view.at(key).get<int64_t>()<0||view.at(key).get<uint64_t>()>UINT32_MAX)
                throw std::runtime_error("image_view: Texture view address requires bounded unsigned integers");
        if(!view.at("image_id").get<uint32_t>()||view.at("mip").get<uint32_t>()>=32||view.at("face").get<uint32_t>()>=6||view.value("uniform",std::string{}).empty())
            throw std::runtime_error("image_view: Texture view has an invalid image/mip/face/uniform identity");
    }
    if(options.singleThread)throw std::runtime_error("unsupported_mode: Serial thread emulation is not valid for this multi-context GLES replay backend");
    if (!std::filesystem::is_regular_file(runner)) throw std::runtime_error("missing_tool: Configure the owned gles_retrace runner");
    if (selection.call > std::numeric_limits<unsigned>::max()) throw std::runtime_error("usage: GLES call number exceeds runner range");
    DeviceLock lock(adb.serial, adb.cancel);
    const auto hash = CachedSha256File(capture.source, adb.cancel);
    if (!capture.fingerprint.empty() && hash != capture.fingerprint) throw std::runtime_error("capture_changed: Reopen the changed trace");
    const auto toolHash = CachedSha256File(runner, adb.cancel);
    int inspectionProtocol=0,stateProtocol=0,sourceProtocol=0,postProtocol=0,viewProtocol=0,subdrawProtocol=0,stageProtocol=0,diagnosticProtocol=0,programSourcesProtocol=0,programCacheProtocol=0,compilerAbi=1,sessionProtocol=0;
    {
        std::ifstream input(std::filesystem::u8path(runner.u8string()+".capabilities.json"));
        if(input){const auto capability=Json::parse(input);if(capability.value("binary_sha256",std::string{})==toolHash){inspectionProtocol=capability.value("inspection_protocol",0);stateProtocol=capability.value("state_protocol",0);sourceProtocol=capability.value("source_edit_protocol",0);postProtocol=capability.value("postvs_protocol",0);viewProtocol=capability.value("image_view_protocol",0);subdrawProtocol=capability.value("subdraw_protocol",0);stageProtocol=capability.value("stage_probe_protocol",0);diagnosticProtocol=capability.value("diagnostic_protocol",0);programSourcesProtocol=capability.value("program_sources_protocol",0);programCacheProtocol=capability.value("program_cache_protocol",0);compilerAbi=capability.value("compiler_cache_abi",1);sessionProtocol=capability.value("state_cache_protocol",0);}}
    }
    if(options.compilerWorkers<1||options.compilerWorkers>8)throw std::runtime_error("usage: Compiler workers must be 1..8");
    if(options.timeout.count()<10||options.timeout.count()>1800)throw std::runtime_error("usage: GLES replay timeout must be 10..1800 seconds");
    if(options.preparePrograms&&(programCacheProtocol!=1||!options.programCache||!options.shaderOverride.empty()||options.diagnostic||options.postVs||!options.imageView.empty()))throw std::runtime_error("usage: Program preparation requires the compiler-capable runner and no selected-call override/view");
    // Old binary-backed game captures avoid an extra prefix scan. Source-retaining
    // captures and ordinary self-contained fixtures enable preparation automatically.
    bool sourceCapture=!capture.header.value("replay",Json::object()).value("indexed_window",false);
    const auto manifestPath=GlesTraceManifestPath(capture.source,adb.cancel,hash);
    if(std::filesystem::is_regular_file(manifestPath)){std::ifstream input(manifestPath);const auto manifest=Json::parse(input);if(manifest.value("api",std::string{})=="gles"&&manifest.at("trace").value("sha256",std::string{})==hash)sourceCapture|=manifest.value("shader_sources",Json::object()).value("policy_applied",false);}
    const bool useProgramCache=programCacheProtocol==1&&options.programCache&&(sourceCapture||options.preparePrograms);
    phase("host_identity_ms");
    Json identity{{"schema", 1}, {"trace", hash}, {"runner", toolHash}, {"serial", adb.serial},
                  {"driver_build", adb.Shell({"getprop", "ro.build.fingerprint"})},
                  {"call", selection.call}, {"draw", selection.draw}, {"benchmark", options.benchmark}, {"single_thread", options.singleThread},
                  {"value_pool",options.valuePool},{"packed_arrays",options.packedArrays},{"inspection_protocol",inspectionProtocol},{"state_protocol",stateProtocol}};
    identity["program_cache"]=useProgramCache;
    const bool sourceMetadataNeeded=selection.draw||capture.header.value("replay",Json::object()).value("emulate_multi_draw",false);
    auto programSources=programSourcesProtocol==1&&sourceMetadataNeeded?ReadGlesProgramSources(capture.source,hash,adb.cancel):Json::object();
    // Local lookup receipts do not change shader semantics or replay identity.
    programSources.erase("application_cache_resolution");
    if(!programSources.empty())identity["program_sources_sha256"]=Sha256Text(programSources.dump());
    const bool emulateMulti=capture.header.value("replay",Json::object()).value("emulate_multi_draw",false);
    if(emulateMulti&&capture.header.at("replay").value("verified_trace_sha256",std::string{})!=hash)
        throw std::runtime_error("invalid_manifest: Explicit multi-draw emulation requires checksum-bound artifact metadata");
    identity["explicit_multi_emulation"]=emulateMulti;
    identity["mesh_instance"]=options.meshInstance;
    identity["post_vs"]=options.postVs;
    identity["subdraw"]=options.subdraw;
    if(options.checkpointAudit){
        std::ifstream input(std::filesystem::u8path(runner.u8string()+".capabilities.json"));const auto metadata=Json::parse(input);
        if(metadata.value("binary_sha256",std::string{})!=toolHash||metadata.value("checkpoint_audit_protocol",0)!=1)throw std::runtime_error("missing_tool: Build the current owned runner for checkpoint boundary auditing");
        identity["checkpoint_audit_before"]=capture.header.value("replay",Json::object()).value("first_call",selection.call);
    }
    if(options.stageProbe){if(stageProtocol!=1)throw std::runtime_error("missing_tool: Binary vertex-stage probing requires the current owned runner");identity["binary_stage_probe"]=true;}
    if(options.diagnostic){if(diagnosticProtocol!=1)throw std::runtime_error("missing_tool: GLES diagnostic rendering requires the current owned runner");identity["diagnostic"]=options.diagnostic;identity["uv_varying"]=options.uvVarying;}
    if(options.subdraw>=0&&subdrawProtocol!=1)throw std::runtime_error("missing_tool: GLES subdraw selection requires the current multi-draw-capable owned runner");
    if(!options.shaderOverride.empty()){
        if(stateProtocol!=1||sourceProtocol!=1)throw std::runtime_error("missing_tool: GLES shader editing requires the current source-edit-capable owned runner");
        identity["shader_override_sha256"]=Sha256Text(options.shaderOverride.dump());
    }
    if(options.postVs&&postProtocol!=1)throw std::runtime_error("missing_tool: GLES post-VS readback requires the current transform-feedback-capable owned runner");
    if(!options.imageView.empty()){
        if(viewProtocol!=1)throw std::runtime_error("missing_tool: GLES texture subresources require the current image-view-capable owned runner");
        identity["image_view_sha256"]=Sha256Text(options.imageView.dump());
    }
    const auto output = cache / ("gles-android-" + Sha256Text(identity.dump()));
    const auto image = output / "output.png", marker = output / "replay.json", log = output / "replay.log";
    std::optional<GlesReplayResult> cachedForWarmup;
    if (!options.fresh && !options.profile && !options.preparePrograms && std::filesystem::is_regular_file(marker)) {
        try {
            std::ifstream in(marker); const auto m = Json::parse(in);
            if(inspectionProtocol==1&&m.at("identity")==identity){
                bool valid=true;
                for(auto entry=m.at("files").begin();entry!=m.at("files").end();++entry)
                    if(entry.value()!=Sha256File(output/std::filesystem::u8path(entry.key()),adb.cancel)){valid=false;break;}
                if(valid){auto cached=ReadGlesInspection(output,selection.call);cached.cacheHit=true;if(options.checkpointAudit){std::ifstream audit(output/"checkpoint-audit.json");cached.checkpointAudit=Json::parse(audit);}if(std::filesystem::is_regular_file(output/"program-cache.json")){std::ifstream input(output/"program-cache.json");cached.programCache=Json::parse(input);}if(useProgramCache&&options.warmOnOpen)cachedForWarmup=std::move(cached);else return cached;}
            }
            if (!cachedForWarmup&&m.at("identity") == identity && m.at("image_sha256") == Sha256File(image, adb.cancel)) {
                LoadImage(image); return {image, log, true};
            }
        } catch (...) { if (adb.cancel && adb.cancel->load()) throw; }
    }
    std::filesystem::create_directories(output);
    const bool prepareOnly=options.preparePrograms||cachedForWarmup.has_value();
    const auto token = Sha256Text(identity.dump() + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())).substr(0, 20);
    // One reusable input slot per app/device bounds retained storage. DeviceLock
    // serializes replay, replacement and recovery across both GUI and CLI.
    const std::string root = "files/gfxrecon-gles-replay-v1";
    const auto remote = root + "/runs/" + token;
    const auto absolute = "/data/data/" + package + "/" + remote;
    const auto rootAbsolute = "/data/data/" + package + "/" + root;
    const auto bytes = std::filesystem::file_size(capture.source);
    constexpr uint64_t quota = uint64_t{4} * 1024 * 1024 * 1024;
    if (bytes + 3 * std::filesystem::file_size(runner) > quota)
        throw std::runtime_error("replay_quota: Trace and runner exceed the 4 GiB Android replay input quota");
    Json journal{{"schema", 1}, {"serial", adb.serial}, {"package", package}, {"owned_directory", remote},
        {"input_directory", root}, {"trace_sha256", hash}, {"runner_sha256", toolHash},
        {"input_quota_bytes", quota}, {"cleanup_pending", true}};
    const auto journalPath = output / "device-replay.json";
    AtomicJson(journalPath, journal);
    // A runner writes its own PID before exec. Never kill an unrelated recycled
    // PID: /proc's executable argument must equal our unique per-run copy.
    const auto stopScript = [](const std::string& dir) {
        return "if test -f " + QuoteAndroidArgument(dir + "/pid") + "; then replay_pid=$(cat " + QuoteAndroidArgument(dir + "/pid") +
            "); case \"$replay_pid\" in ''|*[!0-9]*) ;; *) if test \"$(readlink /proc/$replay_pid/exe 2>/dev/null)\" = " +
            QuoteAndroidArgument(dir + "/runner") + "; then kill -KILL \"$replay_pid\" 2>/dev/null || true; fi;; esac; fi; ";
    };
    // Recover interrupted runs before starting another. Only generated hexadecimal
    // run directories under this fixed, app-private cache are ever removed.
    const auto recover = RecoverRunsScript(rootAbsolute);
    adb.Shell({"run-as", package, "sh", "-c", recover});
    const auto matches = [&](const std::string& file, const std::string& digest) {
        if(file==root+"/input.trace") {
            // Reuse the verified digest while inode, size and nanosecond change/
            // modification times are unchanged. Replacement or writes rehash it.
            const auto q=QuoteAndroidArgument(file),proof=QuoteAndroidArgument(file+".verified");
            const auto script="if test -f "+q+"; then input_stat=$(stat -c '%s:%y:%z:%i' "+q+") || exit 1; input_proof="+
                QuoteAndroidArgument(digest+"|")+"\"$input_stat\"; if test -f "+proof+" && test \"$(cat "+proof+")\" = \"$input_proof\"; then printf '%s ' "+QuoteAndroidArgument(digest)+
                "; elif input_sum=$(sha256sum "+q+") && test \"${input_sum%% *}\" = "+QuoteAndroidArgument(digest)+
                "; then printf '%s' \"$input_proof\" > "+proof+"; printf '%s ' "+QuoteAndroidArgument(digest)+"; fi; fi";
            return adb.Shell({"run-as",package,"sh","-c",script})==digest+" ";
        }
        const auto result = adb.Shell({"run-as", package, "sh", "-c", "if test -f " + QuoteAndroidArgument(file) +
            "; then sha256sum " + QuoteAndroidArgument(file) + "; fi"});
        return result.rfind(digest + " ", 0) == 0;
    };
    const auto remoteTrace = root + "/input.trace", remoteRunner = root + "/runner";
    const auto cleanup = [&] {
        const auto result = adb.TryShell({"run-as", package, "sh", "-c", stopScript(absolute) + "rm -rf " + QuoteAndroidArgument(remote)}, true);
        journal["cleanup_pending"] = !result.Success();
        AtomicJson(journalPath, journal);
    };
    try {
        // Remove interrupted upload fragments from this input slot before replacing
        // it; never retain a second full trace beside the old one.
        adb.Shell({"run-as", package, "sh", "-c", "rm -f " + QuoteAndroidArgument(root) + "/*.upload-*"});
        const bool traceReused = matches(remoteTrace, hash);
        journal["trace_upload_reused"] = traceReused;
        if (!traceReused) {
            adb.Shell({"run-as",package,"sh","-c",StopSessionsScript(rootAbsolute)});
            adb.Shell({"run-as", package, "rm", "-f", remoteTrace});
            adb.Put(package, capture.source, remoteTrace);
            if(!matches(remoteTrace,hash))throw std::runtime_error("capture_changed: Uploaded trace no longer matches the replay/preparation identity");
        }
        if (!matches(remoteRunner, toolHash)) {
            adb.Shell({"run-as",package,"sh","-c",StopSessionsScript(rootAbsolute)});
            adb.Shell({"run-as", package, "rm", "-f", remoteRunner});
            adb.Put(package, runner, remoteRunner);
        }
        AtomicJson(journalPath, journal);
        phase("device_input_ms");
        adb.Shell({"run-as", package, "mkdir", "-p", remote});
        if(!options.shaderOverride.empty()){
            const auto source=output/("shader-override-"+token+".json");AtomicJson(source,options.shaderOverride);
            adb.Put(package,source,remote+"/shader-override.json");
        }
        if(!options.imageView.empty()){
            const auto source=output/("image-view-"+token+".json");AtomicJson(source,options.imageView);adb.Put(package,source,remote+"/image-view.json");
        }
        if(!programSources.empty()){const auto source=output/("program-sources-"+token+".json");AtomicJson(source,programSources);adb.Put(package,source,remote+"/program-sources.json");}
        // Android app SELinux policies can prohibit hard links. A local binary copy
        // gives each process a unique executable path without another ADB upload.
        adb.Shell({"run-as", package, "cp", remoteRunner, remote + "/runner"});
        adb.Shell({"run-as", package, "chmod", "700", remote + "/runner"});
        std::vector<std::string> arguments{absolute + "/runner", "--headless"};
        if(options.benchmark)arguments.push_back("-b");
        if(options.singleThread)arguments.push_back("--singlethread");
        if(inspectionProtocol!=1)arguments.insert(arguments.end(),{"-S",std::to_string(selection.call),"-s",absolute+"/snapshot-"});
        arguments.push_back(rootAbsolute+"/input.trace");
        auto environment = options.profile ? "GFX_GLES_PROFILE=" + QuoteAndroidArgument(absolute+"/profile.json") +
            " GFX_GLES_WINDOW_CALL=" + std::to_string(capture.header.value("replay",Json::object()).value("first_call",uint64_t{0})) + " " : std::string{};
        if(options.valuePool)environment+="GFX_GLES_VALUE_POOL=1 ";
        if(options.packedArrays)environment+="GFX_GLES_PACKED_ARRAYS=1 ";
        if(useProgramCache){environment+="GFX_GLES_PROGRAM_CACHE="+QuoteAndroidArgument(rootAbsolute+"/program-cache")+" GFX_GLES_TRACE_SHA="+hash+" GFX_GLES_DRIVER_BUILD="+QuoteAndroidArgument(identity.at("driver_build").get<std::string>())+" GFX_GLES_COMPILER_WORKERS="+std::to_string(options.compilerWorkers)+" GFX_GLES_COMPILER_SECONDS="+std::to_string(std::max<int64_t>(1,options.timeout.count()-30))+" ";if(prepareOnly)environment+="GFX_GLES_PREPARE_ONLY=1 ";}
        if(emulateMulti)environment+="GFX_GLES_EMULATE_MULTI_DRAW=1 ";
        if(selection.draw)environment+="GFX_GLES_MESH_INSTANCE="+std::to_string(options.meshInstance)+" ";
        if(selection.draw&&subdrawProtocol==1)environment+="GFX_GLES_SUBDRAW="+std::to_string(options.subdraw)+" ";
        if(options.postVs)environment+="GFX_GLES_POSTVS=1 ";
        if(options.stageProbe)environment+="GFX_GLES_STAGE_PROBE=1 ";
        if(!programSources.empty())environment+="GFX_GLES_PROGRAM_SOURCES="+QuoteAndroidArgument(absolute+"/program-sources.json")+" ";
        if(options.checkpointAudit)environment+="GFX_GLES_CHECKPOINT_AUDIT="+QuoteAndroidArgument(absolute+"/checkpoint-audit.json")+" GFX_GLES_CHECKPOINT_BEFORE="+std::to_string(identity.at("checkpoint_audit_before").get<uint64_t>())+" ";
        if(options.diagnostic){const char* modes[]{"original","solid","wire","depth","uv","outline"};environment+="GFX_GLES_DIAGNOSTIC="+QuoteAndroidArgument(modes[options.diagnostic])+" ";if(!options.uvVarying.empty())environment+="GFX_GLES_UV_VARYING="+QuoteAndroidArgument(options.uvVarying)+" ";}
        if(!options.imageView.empty())environment+="GFX_GLES_IMAGE_VIEW="+QuoteAndroidArgument(absolute+"/image-view.json")+" ";
        if(!options.shaderOverride.empty())environment+="GFX_GLES_SHADER_OVERRIDE="+QuoteAndroidArgument(absolute+"/shader-override.json")+" ";
        if(inspectionProtocol==1)environment+="GFX_GLES_OUTPUT="+QuoteAndroidArgument(absolute)+" GFX_GLES_SELECT_CALL="+std::to_string(selection.call)+" GFX_GLES_RESOURCES="+(selection.draw?"1 ":"0 ");
        const auto window=capture.header.value("replay",Json::object());
        const bool boundedWindow=window.value("indexed_window",false)&&window.contains("first_call")&&window.contains("last_call")&&
            window.at("first_call").is_number_integer()&&window.at("last_call").is_number_integer()&&
            window.at("first_call").get<int64_t>()>0&&window.at("last_call").get<int64_t>()>=window.at("first_call").get<int64_t>();
        const bool attemptResidentState = options.stateCache && !options.preparePrograms && !options.checkpointAudit;
        const auto warnFallback = [&](std::string reason) {
            timings["state_cache_fallback"] = reason;
            LOGW("gles-replay") << "GLES resident state unavailable. Replaying full history. " << reason;
        };
        constexpr std::string_view fallbackPrefix = "state_cache_unavailable: ";
        const auto readFallback = [&](std::string_view line) {
            if (line.substr(0, fallbackPrefix.size()) != fallbackPrefix || timings.contains("state_cache_fallback")) return;
            const auto reason = line.substr(fallbackPrefix.size());
            const auto record = Json::parse(reason, nullptr, false);
            const auto error = record.is_object() ? record.find("error") : record.end();
            warnFallback(error != record.end() && error->is_string() ? error->get<std::string>() : std::string(reason));
        };
        const char* ineligible = nullptr;
        if (sessionProtocol != 1) ineligible = "The configured Android runner lacks resident state support.";
        else if (!useProgramCache) ineligible = "Resident state requires the prepared program cache and a source-backed capture.";
        else if (!boundedWindow || window.value("initial_state", std::string{}) != "complete_history_baseline")
            ineligible = "The capture lacks an indexed full-history window.";
        if (attemptResidentState && !ineligible) {
            Json sessionIdentity{{"trace",hash},{"runner",toolHash},{"serial",adb.serial},{"driver_build",identity.at("driver_build")},{"first",window.at("first_call")},{"last",window.at("last_call")},{"program_sources",Sha256Text(programSources.dump())},{"benchmark",options.benchmark},{"value_pool",options.valuePool},{"packed_arrays",options.packedArrays}};
            environment+="GFX_GLES_STATE_CACHE="+QuoteAndroidArgument(rootAbsolute+"/sessions/"+Sha256Text(sessionIdentity.dump()))+" GFX_GLES_SESSION_BOUNDARY="+std::to_string(window.at("first_call").get<uint64_t>())+" GFX_GLES_SESSION_LAST="+std::to_string(window.at("last_call").get<uint64_t>())+" ";
        } else if (attemptResidentState && !prepareOnly) {
            warnFallback(ineligible);
        }
        const auto launch = "echo $$ > " + QuoteAndroidArgument(absolute + "/pid") + "; " +
            environment + "exec " + AndroidCommand(arguments);
        phase("device_launch_setup_ms");
        const auto request = AndroidCommand({"run-as", package, "timeout", "-s", "KILL",std::to_string(options.timeout.count()-5), "sh", "-c", launch});
        const auto invocationStarted=std::chrono::steady_clock::now();
        std::function<void(std::string_view)> onOutputLine;
        if (attemptResidentState && !ineligible && !prepareOnly) onOutputLine = readFallback;
        const auto process = adb.Run({"shell", request}, {}, {}, false, options.timeout, onOutputLine);
        const auto invocationElapsed=std::chrono::steady_clock::now()-invocationStarted;
        // Older Windows ADB sign-extends a remote status byte (137 -> -119).
        const int remoteExit=process.exitCode<0&&process.exitCode>=-128?256+process.exitCode:process.exitCode;
        phase("runner_ms");
        { std::ofstream out(log, std::ios::binary); out << process.output << "\n[gles-replay] exit_code=" << process.exitCode
            << " elapsed_ms=" << std::chrono::duration<double,std::milli>(invocationElapsed).count()
            << " cancelled=" << process.cancelled << " timed_out=" << process.timedOut << '\n'; }
        if (onOutputLine && !timings.contains("state_cache_fallback")) {
            const auto marker = process.output.find(fallbackPrefix);
            if (marker != std::string::npos)
                readFallback(std::string_view(process.output).substr(marker, process.output.find_first_of("\r\n", marker) - marker));
        }
        if (process.cancelled) throw std::runtime_error("cancelled: Android GLES replay cancelled");
        // Android timeout -s KILL returns 137. An earlier SIGKILL can also be
        // OOM; classify it as a deadline only once the native budget elapsed.
        if (process.timedOut || remoteExit == 124 ||
            (remoteExit==137&&invocationElapsed>=std::chrono::seconds(options.timeout.count()-5)))
            throw std::runtime_error("timeout: Android GLES replay exceeded its deadline");
        constexpr std::string_view unavailablePrefix = "diagnostic_unavailable: ";
        if (!process.Success() && options.diagnostic && options.allowDiagnosticFallback) {
            const auto marker = process.output.find(unavailablePrefix);
            if (marker != std::string::npos) {
                const auto start = marker + unavailablePrefix.size();
                throw DiagnosticUnavailable(process.output.substr(start, process.output.find_first_of("\r\n", start) - start));
            }
        }
        if (!process.Success() || process.output.find("no current context") != std::string::npos ||
            process.output.find("ignoring call to unavailable function") != std::string::npos ||
            process.output.find("failed to link") != std::string::npos)
            throw std::runtime_error("replay_failed: Android runner failed; see " + log.u8string() + "\n" + process.output.substr(0, 2000));
        Json programReport=Json::object();
        if(useProgramCache){adb.Get(package,remote+"/program-cache.json",output/"program-cache.json");std::ifstream input(output/"program-cache.json");programReport=Json::parse(input);if(programReport.value("schema",std::string{})!="gfx-gles-program-cache/1"||programReport.value("trace_sha256",std::string{})!=hash||programReport.value("compiler_abi",0)!=compilerAbi)throw std::runtime_error("invalid_readback: Invalid native program-cache report");
            Json summary=Json::object();for(const auto* field:{"prepare_ms","workers","cache_hits","cache_misses","ready_programs","binary_loads","skipped_compile_calls","source_fallback_links","complete","unavailable"})if(programReport.contains(field))summary[field]=programReport.at(field);timings["program_cache"]=summary;}
        if(prepareOnly){cleanup();phase("retrieve_validate_cleanup_ms");timings["total_ms"]=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-started).count();auto result=cachedForWarmup?std::move(*cachedForWarmup):GlesReplayResult{};result.diagnostics=log;result.timings=timings;result.programCache=programReport;return result;}
        if(inspectionProtocol==1){
            const auto staging=output/("artifacts-"+token);std::filesystem::create_directory(staging);
            struct Remove {std::filesystem::path path;~Remove(){std::error_code error;std::filesystem::remove_all(path,error);}} remove{staging};
            const auto transport=adb.PrepareArtifactTransport(options.artifactTransport);ArtifactTransferStats transfer;
            adb.GetReplayFiles(package,remote,staging,true,AndroidTransferTimeout(128ull*1024*1024),transport,&transfer);
            timings["artifact_transfer"]={{"codec",transfer.codec},{"integrity",transfer.integrity},{"raw_bytes",transfer.rawBytes},{"wire_bytes",transfer.wireBytes}};
            ReadGlesInspection(staging,selection.call);
            for(const auto& entry:std::filesystem::directory_iterator(staging))std::filesystem::copy_file(entry.path(),output/entry.path().filename(),std::filesystem::copy_options::overwrite_existing);
            auto result=ReadGlesInspection(output,selection.call);
            if(std::filesystem::is_regular_file(staging/"session.json")){std::ifstream input(staging/"session.json");timings["state_cache"]=Json::parse(input);}
            result.programCache=programReport;
            if(options.checkpointAudit){
                std::ifstream audit(output/"checkpoint-audit.json");result.checkpointAudit=Json::parse(audit);audit.close();
                if(result.checkpointAudit.value("schema",std::string{})!="gfx-gles-checkpoint-audit/1"||result.checkpointAudit.value("restorable",true)||result.checkpointAudit.at("boundary").at("before_call")!=identity.at("checkpoint_audit_before"))throw std::runtime_error("invalid_readback: Invalid checkpoint boundary audit");
                result.checkpointAudit["identity"]=identity;AtomicJson(output/"checkpoint-audit.json",result.checkpointAudit);
            }
            if(options.stageProbe&&!result.pipeline.contains("binary_stage_probe"))throw std::runtime_error("invalid_readback: Native binary-stage probe result is missing");
            if(options.diagnostic&&!result.pipeline.value("diagnostic",Json::object()).value("available",false))throw std::runtime_error("invalid_readback: Native diagnostic execution result is missing");
            if(selection.draw&&subdrawProtocol==1&&result.subdraws.value("selected",-2)!=options.subdraw)throw std::runtime_error("invalid_readback: GLES replay did not return the requested subdraw scope");
            if(!options.imageView.empty()&&result.imageView!=options.imageView)throw std::runtime_error("invalid_readback: GLES texture readback did not match the requested mip/layer/face/slice");
            if(!options.shaderOverride.empty()){
                const auto report=result.pipeline.value("shader_override",Json::object());
                if(!report.value("success",false))throw std::runtime_error("shader_compile_failed: "+report.value("error",std::string("Runner did not return native compiler/linker status")));
                if(!options.shaderOverride.value("compile_only",false)&&!result.pipeline.contains("effective_program"))throw std::runtime_error("invalid_readback: Applied GLES shader did not provide its effective executable interface");
            }
            if(selection.draw&&stateProtocol==1&&result.pipeline.empty())throw std::runtime_error("no_readback: Runner did not provide selected-call pipeline state");
            if(options.profile){std::ifstream input(output/"profile.json");timings["runner_profile"]=Json::parse(input);}
            if(CachedSha256File(capture.source,adb.cancel)!=hash)throw std::runtime_error("capture_changed: Trace changed during replay");
            Json files=Json::object();
            for(const auto& entry:std::filesystem::directory_iterator(output)){
                const auto name=entry.path().filename().u8string();
                if(entry.path().extension()==".bmp"||entry.path().extension()==".bin"||name=="inspection.json"||name=="pipeline.json"||name=="checkpoint-audit.json")files[name]=Sha256File(entry.path(),adb.cancel);
            }
            AtomicJson(marker,{{"identity",identity},{"files",files}});cleanup();phase("retrieve_validate_cleanup_ms");
            timings["total_ms"]=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-started).count();
            AtomicJson(output/"timings.json",timings);result.timings=timings;return result;
        }
        if(options.profile){
            adb.Get(package,remote+"/profile.json",output/"profile.json");
            std::ifstream input(output/"profile.json");timings["runner_profile"]=Json::parse(input);
        }
        char filename[64]; std::snprintf(filename, sizeof(filename), "/snapshot-%010u.png", static_cast<unsigned>(selection.call));
        if(adb.Shell({"run-as",package,"sh","-c","if test -s "+QuoteAndroidArgument(remote+filename)+"; then printf ready; fi"})!="ready")
            throw std::runtime_error("no_readable_output: Selected call has no color snapshot (possibly a depth-only pass). Configure the current owned GLES runner for attachment readback; see "+log.u8string());
        const auto temporary = output / ("result-" + token + ".png");
        adb.Get(package, remote + filename, temporary);
        LoadImage(temporary);
        if (CachedSha256File(capture.source, adb.cancel) != hash) throw std::runtime_error("capture_changed: Trace changed during Android replay");
        std::filesystem::copy_file(temporary, image, std::filesystem::copy_options::overwrite_existing);
        AtomicJson(marker, Json{{"identity", identity}, {"image_sha256", Sha256File(image, adb.cancel)}});
        std::filesystem::remove(temporary);
        cleanup();
        phase("retrieve_validate_cleanup_ms");
        timings["total_ms"]=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-started).count();
        AtomicJson(output/"timings.json",timings);
        return {image, log, false, timings};
    } catch (...) {
        try { cleanup(); } catch (...) { /* pending journal permits recovery on next replay */ }
        throw;
    }
}
GlesReplayResult ReplayGlesTraceAndroid(const Capture& capture,const GlesReplaySelection& selection,const AdbConnection& adb,const std::optional<std::string>& packageOverride,
                                      const std::filesystem::path& runner,const std::filesystem::path& cache,const GlesReplayOptions& options){
    const auto package = ResolveGlesReplayPackage(capture, adb, packageOverride);
    auto runWithSources=[&](const GlesReplayOptions& request){
        const auto started=std::chrono::steady_clock::now();
        auto result=RunGlesAndroid(capture,selection,adb,package,runner,cache,request);
        // Reuse only a previously collected, checksum-verified local cache.
        // Ordinary replay must never cold-launch or stop the source application.
        if(selection.draw&&!result.pipeline.empty()&&request.shaderOverride.empty()&&!request.diagnostic){
            const auto lookupStarted=std::chrono::steady_clock::now();bool attached=false;std::string failure;
            try{attached=AttachCachedGlesApplicationSources(capture,result.pipeline,cache.parent_path()/"gles-source-cache"/package/"sources.json",adb.cancel);}
            catch(const std::exception& error){if(adb.cancel&&adb.cancel->load())throw;failure=error.what();}
            const auto lookupMs=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-lookupStarted).count();
            if(attached){const auto initial=result.timings;result=RunGlesAndroid(capture,selection,adb,package,runner,cache,request);result.timings["source_association_initial_replay"]=initial;}
            result.timings["source_cache_lookup_ms"]=lookupMs;
            result.timings["total_with_source_association_ms"]=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-started).count();
            if(!failure.empty())result.timings["source_association_unavailable"]=failure;
        }return result;
    };
    if(!options.diagnostic)return runWithSources(options);
    if(options.stageProbe||!options.imageView.empty())throw std::runtime_error("usage: GLES diagnostics cannot combine with stage/subresource probes");
    const auto started=std::chrono::steady_clock::now();auto baselineOptions=options;baselineOptions.diagnostic=0;baselineOptions.fresh=false;baselineOptions.profile=false;baselineOptions.uvVarying.clear();
    auto baseline=runWithSources(baselineOptions);
    const auto unavailable = [&](std::string reason) -> GlesReplayResult {
        if (reason.empty()) reason = "This draw does not support the selected visualization.";
        if (!options.allowDiagnosticFallback) throw std::runtime_error("diagnostic_unavailable: " + reason);
        baseline.diagnosticUnavailable = std::move(reason);
        return std::move(baseline);
    };
    const auto supported=baseline.pipeline.value("diagnostic_capabilities",Json::object());
    if(!supported.value("supported",false))return unavailable(supported.value("unavailable",std::string("Configure the current diagnostic-capable owned runner")));
    if(options.diagnostic==4&&options.uvVarying.empty()){
        const auto modes=supported.value("modes",Json::array());if(std::find(modes.begin(),modes.end(),Json(4))==modes.end())return unavailable(supported.value("uv_unavailable",std::string("UV basis is unavailable")));
    }
    GlesReplayResult result;
    try { result=RunGlesAndroid(capture,selection,adb,package,runner,cache,options); }
    catch (const DiagnosticUnavailable& error) { return unavailable(error.what()); }
    try { return ComposeDiagnostic(baseline, std::move(result), selection.call, options.diagnostic, options.subdraw, started); }
    catch (const DiagnosticUnavailable& error) { return unavailable(error.what()); }
}
void CleanupGlesReplayAndroid(const AdbConnection& adb, const std::string& package,bool stateOnly) {
    CheckReplayPackage(package);
    DeviceLock lock(adb.serial, adb.cancel);
    const auto root = "/data/data/" + package + "/files/gfxrecon-gles-replay-v1";
    adb.Shell({"run-as", package, "sh", "-c", StopSessionsScript(root)+(stateOnly?std::string{}:RecoverRunsScript(root)+"; rm -rf "+QuoteAndroidArgument(root))});
}
} // namespace gfx
