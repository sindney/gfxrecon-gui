#include "capture/save_capture.h"
#include "core/artifacts.h"
#include "core/gles_capability.h"
#include "shaders/gles_source_cache.h"
#include <fstream>
#include <vector>
#include <stdexcept>

namespace gfx::tests {
namespace {
void Require(bool value,const char* text){if(!value)throw std::runtime_error(text);}
template<class F>void Rejected(F work){bool failed=false;try{work();}catch(...){failed=true;}Require(failed,"Invalid capture save unexpectedly succeeded");}
}
void RunCaptureSaveTests(const std::filesystem::path& root){
    const auto folder=std::filesystem::absolute(root/"capture-save-tests");std::filesystem::create_directories(folder);
    const auto source=folder/"original.gfxr";
    {std::ofstream out(source,std::ios::binary);std::vector<char> bytes(3*1024*1024);for(size_t i=0;i<bytes.size();++i)bytes[i]=static_cast<char>(i%251);out.write(bytes.data(),bytes.size());}
    const auto hash=Sha256File(source);
    Require(SaveCaptureFile(source,source,hash).destination==source,"Default save changed capture location");
    const auto chosen=folder/std::filesystem::u8path(u8"chosen folder/雪地 & frame 01");
    const auto saved=SaveCaptureFile(source,chosen,hash);
    Require(saved.destination.extension()==".gfxr"&&saved.sha256==hash&&Sha256File(saved.destination)==hash,"Renamed Unicode copy differs from original");
    const auto occupied=folder/"occupied.gfxr";
    {std::ofstream out(occupied);out<<"keep this file";}
    const auto previous=Sha256File(occupied);
    Rejected([&]{SaveCaptureFile(source,occupied,hash);});
    Require(Sha256File(occupied)==previous,"Unconfirmed save overwrote destination");
    SaveCaptureFile(source,occupied,hash,true);Require(Sha256File(occupied)==hash,"Confirmed replacement failed");
    Rejected([&]{SaveCaptureFile(source,folder/"changed.gfxr","incorrect hash");});
    std::atomic_bool cancel{true};Rejected([&]{SaveCaptureFile(source,folder/"cancelled.gfxr",hash,false,&cancel);});
    Require(!std::filesystem::exists(folder/"cancelled.gfxr"),"Cancelled save published a file");
    Rejected([&]{SaveCaptureFile(source,occupied/"invalid.gfxr",hash);});
    Rejected([&]{SaveCaptureFile(source,folder/"wrong.txt",hash);});
    Rejected([&]{SaveCaptureFile(folder/"missing.gfxr",folder/"missing-copy.gfxr");});
    SaveCaptureFile(source,folder/"upper.GFXR",hash);
    Require(Sha256File(source)==hash,"Saving modified the original capture");
    const auto trace=folder/"capture.trace";{std::ofstream out(trace);out<<"embedded GLES replay payload";}
    const auto traceHash=Sha256File(trace);
    AtomicJson(folder/"manifest.json",{{"api","gles"},{"package","test.gles"},{"replay",{{"initial_state","complete_history_baseline"},{"warmup_frames",2},{"window_frames",1}}},
        {"trace",{{"path",trace.u8string()},{"sha256",traceHash},{"bytes",std::filesystem::file_size(trace)}}}});
    AtomicJson(folder/"complete.json",{{"complete",true},{"sha256",traceHash}});
    std::filesystem::create_directories(folder/"frames");{std::ofstream out(folder/"frames/capture.png");out<<"capture preview";}
    const std::string glsl="#version 310 es\nvoid main(){}\n";
    const Json sources{{"schema","gfx-gles-program-sources/1"},{"trace_sha256",traceHash},{"programs",Json::array({{{"format",1},{"binary_sha256",std::string(64,'b')},{"stages",Json::array({{{"stage","vertex"},{"source",glsl},{"source_sha256",Sha256Text(glsl)}}})}}})}};
    WriteGlesProgramSources(trace,traceHash,sources);
    const auto savedTrace=SaveCaptureFile(trace,folder/"chosen folder/renamed.trace",traceHash);
    const auto savedManifest=GlesTraceManifestPath(savedTrace.destination);
    std::ifstream manifestInput(savedManifest);const auto manifest=Json::parse(manifestInput);
    manifestInput.close();
    Require(manifest.at("trace").at("path")==savedTrace.destination.u8string()&&manifest.at("replay").at("warmup_frames")==2,"GLES Save As lost replay metadata");
    Require(std::filesystem::is_regular_file(savedManifest.parent_path()/"complete.json")&&std::filesystem::is_regular_file(savedManifest.parent_path()/"frames/capture.png"),"GLES Save As lost capture sidecars");
    Require(ReadGlesProgramSources(savedTrace.destination,traceHash)==sources,"GLES Save As lost its hash-bound application GLSL source companion");
    for(const auto& file:std::filesystem::recursive_directory_iterator(folder))Require(file.path().extension()!=".partial","Failed save left partial output");
    Require(folder.parent_path()==std::filesystem::absolute(root)&&!std::filesystem::is_symlink(folder),"Unsafe save-test cleanup");
    std::filesystem::remove_all(folder);
}
}
