#include "capture/save_capture.h"
#include "core/artifacts.h"
#include "core/gles_capability.h"
#include "shaders/gles_source_cache.h"
#include <fstream>
#include <chrono>
#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <vector>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace gfx {
CaptureSaveResult SaveCaptureFile(const std::filesystem::path& input, std::filesystem::path destination,
    const std::string& expectedHash, bool replaceExisting, const std::atomic_bool* cancel) {
    const auto source=std::filesystem::absolute(input).lexically_normal();
    if(destination.empty()||destination.filename().empty())throw std::runtime_error("Choose a capture filename");
    const std::string requiredExt=source.extension()==".trace"?".trace":".gfxr";
    if(destination.extension().empty())destination+=requiredExt;
    auto extension=destination.extension().u8string();std::transform(extension.begin(),extension.end(),extension.begin(),[](unsigned char c){return static_cast<char>(std::tolower(c));});
    if(extension!=requiredExt)throw std::runtime_error("Save the capture with a "+requiredExt+" extension");
    destination.replace_extension(requiredExt);
    destination=std::filesystem::absolute(destination).lexically_normal();
    if(!std::filesystem::is_regular_file(source)||!std::filesystem::file_size(source))throw std::runtime_error("The completed capture is missing or empty");
    const auto hash=Sha256File(source,cancel);
    if(!expectedHash.empty()&&hash!=expectedHash)throw std::runtime_error("Capture changed after completion; the original was not overwritten");
    if(std::filesystem::exists(destination)&&std::filesystem::equivalent(source,destination))return {source,destination,hash};
    if(std::filesystem::exists(destination)&&(!replaceExisting||!std::filesystem::is_regular_file(destination)))
        throw std::runtime_error("The destination already exists; choose another name or confirm replacement in Save As");
    std::filesystem::create_directories(destination.parent_path());
    auto pending=destination;pending+=std::string(".")+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())+".partial";
    struct Cleanup {std::filesystem::path file;~Cleanup(){std::error_code ignored;std::filesystem::remove(file,ignored);}} cleanup{pending};
    {
        std::ifstream in(source,std::ios::binary);std::ofstream out(pending,std::ios::binary);
        if(!in||!out)throw std::runtime_error("Cannot open capture save destination");
        std::vector<char> buffer(1024*1024);
        while(in.read(buffer.data(),buffer.size())||in.gcount()) {
            if(cancel&&cancel->load())throw std::runtime_error("Capture save cancelled");
            if(!out.write(buffer.data(),in.gcount()))throw std::runtime_error("Capture save failed; check space and destination permissions");
        }
        if(in.bad())throw std::runtime_error("Cannot read completed capture");
        out.close();if(!out)throw std::runtime_error("Cannot finalize capture copy");
    }
    if(Sha256File(pending,cancel)!=hash||Sha256File(source,cancel)!=hash)throw std::runtime_error("Capture changed during saving; destination was not replaced");
    if(requiredExt==".trace") {
        const auto programSources=ReadGlesProgramSources(source,hash,cancel);
        if(!programSources.empty())WriteGlesProgramSources(destination,hash,programSources,cancel);
        const auto metadata=GlesTraceManifestPath(source,cancel);
        if(std::filesystem::is_regular_file(metadata)) {
            std::ifstream inputMetadata(metadata);auto manifest=Json::parse(inputMetadata);
            if(manifest.at("trace").value("sha256",std::string{})!=hash ||
               manifest.at("trace").value("bytes",uint64_t{0})!=std::filesystem::file_size(source))
                throw std::runtime_error("Capture manifest does not match the saved trace");
            const auto assets=std::filesystem::u8path(destination.u8string()+".assets")/hash;
            std::filesystem::create_directories(assets);
            // Trace blobs are embedded in .trace. Preserve capture evidence and
            // previews too, with independent names for each saved trace/hash.
            for(const auto& name:{"complete.json","frames"}) {
                const auto from=metadata.parent_path()/name,to=assets/name;
                if(!std::filesystem::exists(from))continue;
                if(std::filesystem::is_symlink(from))throw std::runtime_error("Cannot save linked GLES sidecar");
                if(std::filesystem::is_directory(from)) {
                    std::filesystem::create_directories(to);
                    for(const auto& entry:std::filesystem::directory_iterator(from)) {
                        if(cancel&&cancel->load())throw std::runtime_error("Capture save cancelled");
                        if(!entry.is_regular_file()||entry.is_symlink())throw std::runtime_error("Invalid GLES frame sidecar");
                        std::filesystem::copy_file(entry.path(),to/entry.path().filename(),std::filesystem::copy_options::overwrite_existing);
                    }
                }else std::filesystem::copy_file(from,to,std::filesystem::copy_options::overwrite_existing);
            }
            manifest["trace"]["path"]=destination.u8string();
            if(manifest["trace"].contains("frame_preview"))manifest["trace"]["frame_preview"]=(assets/"frames/capture.png").u8string();
            AtomicJson(assets/"manifest.json",manifest);
        }
    }
    if(cancel&&cancel->load())throw std::runtime_error("Capture save cancelled");
#ifdef _WIN32
    const DWORD flags=MOVEFILE_WRITE_THROUGH|(replaceExisting?MOVEFILE_REPLACE_EXISTING:0);
    if(!MoveFileExW(pending.c_str(),destination.c_str(),flags))throw std::runtime_error("Cannot publish capture copy (Windows error "+std::to_string(GetLastError())+")");
#else
    if(std::filesystem::exists(destination)&&!replaceExisting)throw std::runtime_error("Capture destination appeared during saving");
    std::filesystem::rename(pending,destination);
#endif
    return {source,destination,hash};
}
}
