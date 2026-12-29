#include "analysis/import.h"
#include "analysis/cache.h"
#include "core/artifacts.h"
#include "core/gles_capability.h"
#include "core/log.h"
#include "platform/process.h"

#include <cctype>
#include <cstdlib>
#include <fstream>
#include <stdexcept>

namespace gfx {
namespace {
void Run(const std::string& exe, const std::vector<std::string>& args, const std::atomic_bool* cancel) {
    auto result = RunProcess({exe, args}, cancel);
    if (!result.Success()) throw std::runtime_error(result.cancelled ? "Operation cancelled" :
        result.timedOut ? "Tool timed out" : "Tool exited " + std::to_string(result.exitCode) + ":\n" + result.output);
}
std::string Tool(const std::map<std::string, std::string>& tools, const char* name) {
    const auto found = tools.find(name); return found == tools.end() ? "" : found->second;
}
std::string TrimText(std::string s) {
    const auto a = s.find_first_not_of(" \t\r\n");
    const auto b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}
bool IsDesktopGlCall(std::string_view name) {
    return name.rfind("CGL", 0) == 0 || name.rfind("wgl", 0) == 0 ||
        name.rfind("glX", 0) == 0 || name == "SwapBuffers";
}
bool StartsApitraceCall(const std::string& line, uint64_t& callNo, uint64_t& threadId, size_t& nameStart) {
    size_t i = 0;
    while (i < line.size() && std::isdigit(static_cast<unsigned char>(line[i]))) ++i;
    if (i == 0 || i >= line.size() || line[i] != ' ') return false;
    callNo = std::strtoull(line.c_str(), nullptr, 10);
    ++i;
    threadId = 0;
    if (i < line.size() && line[i] == '@') ++i;
    size_t j = i;
    while (j < line.size() && std::isdigit(static_cast<unsigned char>(line[j]))) ++j;
    if (j > i && j < line.size() && line[j] == ' ') {
        threadId = std::strtoull(line.c_str() + i, nullptr, 10);
        i = j + 1;
    }
    const bool isGl = (i + 2 < line.size() && line[i] == 'g' && line[i + 1] == 'l' && std::isupper(static_cast<unsigned char>(line[i + 2])));
    const bool isEgl = (i + 3 < line.size() && line[i] == 'e' && line[i + 1] == 'g' && line[i + 2] == 'l' && std::isupper(static_cast<unsigned char>(line[i + 3])));
    size_t k = i;
    while (k < line.size() && (std::isalnum(static_cast<unsigned char>(line[k])) || line[k] == '_')) ++k;
    if (k >= line.size() || line[k] != '(') return false;
    if (!isGl && !isEgl && !IsDesktopGlCall(std::string_view(line).substr(i, k-i))) return false;
    nameStart = i;
    return true;
}
Json ParseApitraceValue(const std::string& raw) {
    const auto v = TrimText(raw);
    if (v.empty() || v == "NULL" || v == "nullptr") return nullptr;
    if (v == "GL_TRUE" || v == "EGL_TRUE" || v == "true") return true;
    if (v == "GL_FALSE" || v == "EGL_FALSE" || v == "false") return false;
    if (v.size() >= 2 && v.front() == '"' && v.back() == '"') {
        const auto parsed = Json::parse(v, nullptr, false);
        return parsed.is_string() ? parsed : Json(v);
    }
    // Preserve pointer/offset precision: strtod also accepts hex, but loses bits above 2^53.
    if (v.rfind("0x", 0) == 0 || v.rfind("0X", 0) == 0) return v;
    char* end = nullptr;
    if (std::isdigit(static_cast<unsigned char>(v.front()))) {
        const auto u = std::strtoull(v.c_str(), &end, 10);
        if (end && *end == '\0') return u;
    }
    if (v.front() == '-' || std::isdigit(static_cast<unsigned char>(v.front()))) {
        const auto d = std::strtod(v.c_str(), &end);
        if (end && *end == '\0') return d;
    }
    return v;
}
Json ParseApitraceArgs(const std::string& body) {
    Json args = Json::object();
    int depth = 0; bool inQuote = false;
    size_t start = 0; int positional = 0;
    auto addPart = [&](size_t a, size_t b) {
        const auto seg = TrimText(body.substr(a, b - a));
        if (seg.empty()) return;
        int d = 0; bool q = false; size_t eq = std::string::npos;
        for (size_t i = 0; i < seg.size(); ++i) {
            const char c = seg[i];
            if (c == '"' && (i == 0 || seg[i - 1] != '\\')) q = !q;
            else if (!q) {
                if (c == '{' || c == '(' || c == '[') ++d;
                else if (c == '}' || c == ')' || c == ']') --d;
                else if (d == 0 && c == '=' && i > 0 && seg[i - 1] == ' ' && i + 1 < seg.size() && seg[i + 1] == ' ') { eq = i; break; }
            }
        }
        if (eq != std::string::npos) {
            args[TrimText(seg.substr(0, eq))] = ParseApitraceValue(seg.substr(eq + 1));
        } else {
            args["arg" + std::to_string(positional++)] = ParseApitraceValue(seg);
        }
    };
    for (size_t i = 0; i < body.size(); ++i) {
        const char c = body[i];
        if (c == '"' && (i == 0 || body[i - 1] != '\\')) inQuote = !inQuote;
        else if (!inQuote) {
            if (c == '{' || c == '(' || c == '[') ++depth;
            else if (c == '}' || c == ')' || c == ']') --depth;
            else if (depth == 0 && c == ',') { addPart(start, i); start = i + 1; }
        }
    }
    addPart(start, body.size());
    return args;
}
void ConvertApitraceToJsonl(const std::string& apitraceExe, const std::string& indexerExe, const std::filesystem::path& traceFile,
                            const std::filesystem::path& jsonlFile, const std::string& sourceHash,const std::atomic_bool* cancel) {
    Json header{{"api", "gles"}, {"backend", "apitrace"}, {"source", traceFile.filename().u8string()}};
    // Full-history captures retain startup replay data but browse only the requested window.
    const auto manifestPath = GlesTraceManifestPath(traceFile, cancel);
    bool hasApiManifest = false;
    bool desktopWindow = false;
    if (std::filesystem::is_regular_file(manifestPath)) {
        try {
            std::ifstream manifestInput(manifestPath); const auto manifest = Json::parse(manifestInput);
            if (manifest.value("api", std::string{}) == "gles") {
                hasApiManifest = true;
                const auto& hash = sourceHash;
                if (manifest.at("trace").value("sha256", std::string{}) != hash ||
                    manifest.at("trace").value("bytes", uint64_t{0}) != std::filesystem::file_size(traceFile))
                    throw std::runtime_error("manifest_mismatch: GLES manifest does not belong to this trace");
                header["replay_package"] = manifest.value("package", std::string{});
                if(manifest.contains("replay")){
                    header["replay"] = manifest.at("replay");
                    header["replay"]["verified_trace_sha256"] = hash;
                }
            } else if (manifest.value("schema", std::string{}) == "gfxrecon-desktop-session/1" &&
                       manifest.value("api", std::string{}) == "opengl") {
                if (manifest.at("trace").at("sha256") != sourceHash ||
                    manifest.at("trace").at("bytes") != std::filesystem::file_size(traceFile))
                    throw std::runtime_error("OpenGL capture manifest does not match the trace");
                const auto& replay = manifest.at("replay");
                const auto first = replay.at("first_call").get<uint64_t>();
                const auto last = replay.at("last_call").get<uint64_t>();
                if (first > last || !replay.at("window_frames").get<uint64_t>())
                    throw std::runtime_error("Invalid OpenGL capture frame window");
                header["api"] = "opengl";
                header["replay"] = replay;
                header["replay"]["indexed_window"] = true;
                header["frame_range"] = manifest.at("frame_range");
                hasApiManifest = desktopWindow = true;
            }
        } catch (const Json::exception&) { throw std::runtime_error("Invalid capture manifest beside trace"); }
    }
    const auto dumpFile = jsonlFile.parent_path() / "apitrace.dump";
    ProcessRequest req{apitraceExe, {"dump", "--color=never", "--thread-ids=true", "--multiline=false"}};
    bool nativeWindow=false;
    uint64_t expectedNativeCalls=0,convertedCalls=0;
    if (desktopWindow) {
        const auto& replay = header.at("replay");
        req.arguments.push_back("--calls=" + std::to_string(replay.at("first_call").get<uint64_t>()) +
                                "-" + std::to_string(replay.at("last_call").get<uint64_t>()));
    } else if (header.contains("replay") && header["replay"].value("warmup_frames", uint64_t{0})) {
        const auto warmup=header["replay"].at("warmup_frames").get<uint64_t>();
        const auto window=header["replay"].at("window_frames").get<uint64_t>();
        if(!indexerExe.empty()){
            std::ifstream capability(std::filesystem::u8path(indexerExe+".capabilities.json"));
            if(!capability)throw std::runtime_error("missing_tool: Configured GLES window indexer has no capability sidecar");
            const auto metadata=Json::parse(capability);
            const auto sourceRevision=metadata.value("source_commit",std::string{});
            // The portable-checkpoint build split only changed the Android retracer.
            const bool compatibleSource=sourceRevision=="a15b1ea5d0b9813f9d1e51f5215f46fef54b5671"||
                sourceRevision=="719ecf8f4ed3e248b0546ca7960d08682db8126c";
            if(metadata.value("schema",0)!=1||metadata.value("platform",std::string{})!="native-host-window-index"||metadata.value("window_index_protocol",0)!=1||
               !compatibleSource||metadata.value("binary_sha256",std::string{})!=CachedSha256File(std::filesystem::u8path(indexerExe),cancel))
                throw std::runtime_error("missing_tool: GLES window indexer protocol/source/checksum mismatch");
            const auto windowMeta=jsonlFile.parent_path()/"window-index.json";
            ProcessRequest scan{indexerExe,{traceFile.u8string(),std::to_string(warmup),std::to_string(window),dumpFile.u8string(),windowMeta.u8string()}};
            scan.timeout=std::chrono::seconds(180);const auto scanned=RunProcess(scan,cancel);
            if(scanned.Success()){
                std::ifstream info(windowMeta);const auto bounds=Json::parse(info);
                if(bounds.value("schema",std::string{})!="gfx-gles-window-index/1"||bounds.at("warmup_frames")!=warmup||bounds.at("window_frames")!=window||
                   bounds.at("total_frames")!=warmup+window||bounds.at("first_call").get<uint64_t>()>bounds.at("last_call").get<uint64_t>()||!bounds.at("dumped_calls").get<uint64_t>())
                    throw std::runtime_error("invalid_index: Native GLES window bounds do not match the capture manifest");
                header["replay"]["indexed_window"]=true;header["replay"]["first_call"]=bounds.at("first_call");header["replay"]["last_call"]=bounds.at("last_call");nativeWindow=true;expectedNativeCalls=bounds.at("dumped_calls").get<uint64_t>();
            }else if(scanned.cancelled)throw std::runtime_error("Import cancelled");
            else if(!scanned.timedOut&&scanned.output.find("window_index_fallback:")!=std::string::npos){
                LOGW("import")<<scanned.output;std::error_code error;std::filesystem::remove(dumpFile,error);std::filesystem::remove(windowMeta,error);
            }else throw std::runtime_error(scanned.timedOut?"GLES window indexing timed out":"GLES window indexing failed: "+scanned.output);
        }
        if(!nativeWindow){
            // Obtain native call bounds using the binary reader. Dumping 23M calls
            // just to browse two frames otherwise creates multi-GB text and indexes.
            ProcessRequest scan{apitraceExe, {"info", "--dump-frames", traceFile.generic_u8string()}};
            scan.timeout = std::chrono::seconds(180);
            const auto info = RunProcess(scan, cancel);
            if (!info.Success()) throw std::runtime_error(info.cancelled ? "Import cancelled" : "GLES frame scan failed: " + info.output);
            const auto frames = Json::parse(info.output).at("Frames");
            if (!window || warmup >= frames.size() || window != frames.size() - warmup)
                throw std::runtime_error("manifest_mismatch: GLES replay frame window does not match the trace");
            const auto first = frames.at(warmup).at("FirstCallId").get<uint64_t>();
            const auto last = frames.back().at("LastCallId").get<uint64_t>();
            req.arguments.push_back("--calls=" + std::to_string(first) + "-" + std::to_string(last));
            header["replay"]["indexed_window"] = true;
            header["replay"]["first_call"] = first;
            header["replay"]["last_call"] = last;
        }
    }
    if(!nativeWindow){
        req.arguments.push_back(traceFile.u8string());
        req.stdoutFile = dumpFile;
        req.timeout = std::chrono::seconds(180);
        const auto res = RunProcess(req, cancel);
        if (!res.Success()) throw std::runtime_error(res.cancelled ? "Operation cancelled" :
            res.timedOut ? "apitrace dump timed out" : "apitrace dump failed:\n" + res.output);
    }
    std::ifstream in(dumpFile, std::ios::binary);
    std::ofstream out(jsonlFile, std::ios::binary | std::ios::trunc);
    if (!in || !out) throw std::runtime_error("Cannot open apitrace conversion streams");
    if (!hasApiManifest) {
        std::string line;
        while (std::getline(in, line)) {
            if (cancel && cancel->load()) throw std::runtime_error("Operation cancelled");
            uint64_t call = 0, thread = 0;
            size_t start = 0;
            if (!StartsApitraceCall(line, call, thread, start)) continue;
            const auto name = std::string_view(line).substr(start, line.find('(', start) - start);
            if (name.rfind("egl", 0) == 0) break;
            if (IsDesktopGlCall(name)) {
                header["api"] = "opengl";
                break;
            }
        }
        in.clear();
        in.seekg(0);
        if (!in) throw std::runtime_error("Cannot rewind apitrace conversion stream");
    }
    out << Json{{"header", header}}.dump() << "\n";
    bool haveCurrent = false;
    uint64_t curCall = 0, curTid = 0;
    size_t curNameStart = 0;
    std::string curText;
    uint64_t nextIndex = 1;
    auto flushCurrent = [&]() {
        if (!haveCurrent) return;
        const auto openParen = curText.find('(', curNameStart);
        if (openParen == std::string::npos) { haveCurrent = false; curText.clear(); return; }
        const auto name = curText.substr(curNameStart, openParen - curNameStart);
        const auto closeParen = curText.rfind(')');
        std::string argBody, retText;
        if (closeParen != std::string::npos && closeParen > openParen) {
            argBody = curText.substr(openParen + 1, closeParen - openParen - 1);
            const auto eq = curText.find('=', closeParen + 1);
            if (eq != std::string::npos) retText = TrimText(curText.substr(eq + 1));
        }
        const uint64_t idx = std::max(curCall + 1, nextIndex);
        nextIndex = idx + 1;
        Json func{{"name", name}, {"thread", curTid}, {"call_no", curCall}, {"args", ParseApitraceArgs(argBody)}};
        if (header.at("api") == "opengl" && name == "glShaderSource") {
            auto& args = func.at("args");
            const auto source = args.value("string", std::string{});
            if (source.rfind("&\"", 0) == 0) args["string"] = ParseApitraceValue(source.substr(1));
        }
        if (!retText.empty()) func["return"] = ParseApitraceValue(retText);
        ++convertedCalls;
        out << Json{{"index", idx}, {"function", std::move(func)}}.dump() << "\n";
        haveCurrent = false;
        curText.clear();
    };
    std::string line;
    while (std::getline(in, line)) {
        if (cancel && cancel->load()) throw std::runtime_error("Operation cancelled");
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!haveCurrent && (line.empty() || line.rfind("//", 0) == 0)) continue;
        uint64_t callNo = 0, tid = 0; size_t nameStart = 0;
        if (StartsApitraceCall(line, callNo, tid, nameStart)) {
            flushCurrent();
            haveCurrent = true; curCall = callNo; curTid = tid; curNameStart = nameStart; curText = line;
        } else if (haveCurrent) {
            curText += "\n" + line;
        }
    }
    flushCurrent();
    if(nativeWindow&&convertedCalls!=expectedNativeCalls)throw std::runtime_error("invalid_index: Native GLES dump call count changed during conversion");
    if(in.bad())throw std::runtime_error("Cannot finish reading GLES conversion stream");
    out.close();if(!out)throw std::runtime_error("Cannot finish writing GLES converted index");
    in.close();
    std::error_code ec;
    std::filesystem::remove(dumpFile, ec);
}
} // namespace
bool DetectD3D12Capture(const std::filesystem::path& file, const std::atomic_bool* cancel) {
    if (cancel && cancel->load()) throw std::runtime_error("Import cancelled");
    std::ifstream input(file, std::ios::binary | std::ios::ate);
    if (!input) throw std::runtime_error("Cannot open GFXR capture: " + file.u8string());
    const auto length = input.tellg();
    auto invalid = [](const char* detail) { return std::runtime_error(std::string("Invalid GFXR capture: ") + detail); };
    if (length < 16) throw invalid("truncated file header");
    input.seekg(0);
    auto read = [&](unsigned char* bytes, size_t size) {
        if (!input.read(reinterpret_cast<char*>(bytes), size)) throw invalid("truncated block stream");
    };
    auto littleEndian = [](const unsigned char* bytes, size_t size) {
        uint64_t value = 0;
        for (size_t i = 0; i < size; ++i) value |= uint64_t(bytes[i]) << (i * 8);
        return value;
    };
    unsigned char header[16];
    read(header, sizeof(header));
    if (littleEndian(header, 4) != 0x52584647) throw invalid("unrecognized file signature");
    if (littleEndian(header + 4, 4) != 0 || littleEndian(header + 8, 4) > 1) throw invalid("unsupported file format version");
    const auto options = littleEndian(header + 12, 4);
    const auto end = static_cast<uint64_t>(length);
    uint64_t position = sizeof(header) + options * 8;
    if (position > end) throw invalid("truncated file options");
    while (position < end) {
        if (cancel && cancel->load()) throw std::runtime_error("Import cancelled");
        unsigned char block[12];
        if (end - position < sizeof(block)) throw invalid("truncated block header");
        input.seekg(static_cast<std::streamoff>(position));
        read(block, sizeof(block));
        position += sizeof(block);
        const auto size = littleEndian(block, 8), type = littleEndian(block + 8, 4);
        if (size > end - position) throw invalid("block extends beyond the input file");
        const auto baseType = type & 0x7fffffff;
        if (baseType == 4 || baseType == 6) {
            const auto minimum = 12u + (baseType == 6 ? 8u : 0u) + (type & 0x80000000 ? 8u : 0u);
            if (size < minimum) throw invalid("truncated API call header");
            unsigned char id[4];
            read(id, sizeof(id));
            const auto family = littleEndian(id, sizeof(id)) >> 16;
            if (family == 2 || family == 3) return true;
            if (family == 1) return false;
        }
        position += size;
    }
    return false;
}

ImportResult ImportCapture(const std::filesystem::path& file, const std::filesystem::path& cacheRoot,
                           const std::map<std::string, std::string>& tools, const std::atomic_bool* cancel) {
    ImportResult result;
    if (!std::filesystem::is_regular_file(file)) throw std::runtime_error("Capture file does not exist: " + file.u8string());
    std::string identity = "jsonl";
    auto convert = Tool(tools, "convert"), extract = Tool(tools, "extract");
    const auto apitrace = Tool(tools, "apitrace");
    const bool d3d12 = file.extension() == ".gfxr" && DetectD3D12Capture(file, cancel);
    if (file.extension() == ".gfxr") {
        if (d3d12) {
            const auto directory = std::filesystem::u8path(Tool(tools, "d3d12_tools"));
            const auto converter = directory / "gfxrecon-convert.exe";
            const auto extractor = directory / "gfxrecon-extract.exe";
            if (directory.empty() || !std::filesystem::is_regular_file(converter))
                throw std::runtime_error("missing_tool: Configure the D3D12-enabled converter in d3d12_tools to open this capture.");
            convert = converter.u8string();
            extract = std::filesystem::is_regular_file(extractor) ? extractor.u8string() : "";
        }
        if (convert.empty()) throw std::runtime_error("Configure gfxrecon-convert in Settings > Tools and devices to open .gfxr files.");
        identity = (d3d12 ? "d3d12-" : "") + CachedSha256File(std::filesystem::u8path(FindExecutablePath(convert)), cancel).substr(0, 16);
        identity += "-" + (std::filesystem::is_regular_file(std::filesystem::u8path(extract)) ?
            CachedSha256File(std::filesystem::u8path(extract), cancel).substr(0, 16) : std::string("noextract"));
    } else if (file.extension() == ".trace") {
        const auto exe = FindExecutablePath(apitrace);
        if (exe.empty()) throw std::runtime_error("Configure apitrace in Settings > Tools and devices to open .trace files.");
        std::string manifestIdentity,importVersion="gl-import-2";
        const auto manifestPath = GlesTraceManifestPath(file, cancel);
        if (std::filesystem::is_regular_file(manifestPath)) {
            manifestIdentity = CachedSha256File(manifestPath, cancel);
            std::ifstream input(manifestPath);const auto manifest=Json::parse(input);
            // Old launch-capture indexes omitted the Android replay package.
            // Full-history indexes already carry it and retain their identity.
            if(manifest.value("api",std::string{})=="gles")
                importVersion=manifest.contains("replay")?"gles-import-4":"gles-import-5";
        }
        identity = Sha256Text(CachedSha256File(std::filesystem::u8path(exe), cancel) + importVersion + manifestIdentity).substr(0, 16) + "-noextract";
    }
    const auto cached = OpenCachedCapture(file, cacheRoot, identity, [&](const std::filesystem::path& staging,const std::string& sourceHash) {
        const auto jsonl = staging / "capture.jsonl";
        if (file.extension() == ".gfxr") {
            Run(convert, {"--format", "jsonl", "--output", jsonl.u8string(), file.u8string()}, cancel);
            if (!extract.empty()) {
                try { Run(extract, {"--dir", (staging / "shaders").u8string(), file.u8string()}, cancel); }
                catch (const std::exception& e) { result.message = std::string("Shader extraction failed: ") + e.what() + "\n"; }
            }
        } else if (file.extension() == ".trace") {
            ConvertApitraceToJsonl(FindExecutablePath(apitrace), FindExecutablePath(Tool(tools,"gles_index")), file, jsonl, sourceHash,cancel);
        } else std::filesystem::copy_file(file, jsonl);
        return ReadCapture(jsonl, cancel, d3d12);
    }, cancel);
    result.directory = cached.directory; result.capture = cached.capture; result.cacheHit = cached.hit;
    result.capture->fingerprint = cached.fingerprint;
    result.message += cached.hit ? "Loaded cached index: " : "Indexed ";
    result.message += std::to_string(result.capture->events.size()) + " recorded calls across " + std::to_string(result.capture->frames) + " frames.";
    return result;
}
} // namespace gfx
