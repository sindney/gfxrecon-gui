#include "gui/workspace.h"
#include "gui/inspection_widgets.h"
#include "analysis/image_details.h"
#include "core/artifacts.h"
#include "shaders/syntax.h"
#include "replay/gles_replay.h"
#include "shaders/gles_source_cache.h"
#include <fstream>
#include <sstream>
#include <misc/cpp/imgui_stdlib.h>
#include <algorithm>
#include <functional>

namespace gfx {
namespace {
std::string text(const Json& value){return value.is_null()?"Unknown":value.is_string()?value.get<std::string>():value.dump();}
const Json* shaderStage(const Json& program,const std::string& stage){
    const auto found=program.find("stages");if(found==program.end()||!found->is_array())return nullptr;
    for(const auto& shader:*found)if(shader.value("stage",std::string{})==stage)return &shader;return nullptr;
}
Json summary(const Json& program){Json result=Json::object();for(auto it=program.begin();it!=program.end();++it){const auto& key=it.key();if(key!="attributes"&&key!="uniforms"&&key!="uniform_blocks"&&key!="storage_blocks"&&key!="outputs"&&key!="stages"&&key!="executables")result[key]=it.value();}return result;}
const Json& stageProgram(const Json& binding,const std::string& stage){
    if(binding.contains("stage_programs")&&binding.at("stage_programs").contains(stage)&&binding.contains("executables")){
        const auto key=binding.at("stage_programs").at(stage).get<std::string>();if(binding.at("executables").contains(key))return binding.at("executables").at(key);
    }return binding;
}
}
void Workspace::BuildGlesPipelineView(Json& info,Json& state,std::vector<ShaderStage>& stages) const {
    const auto& binding=glesState_.contains("effective_program")?glesState_.at("effective_program"):glesState_.at("program");
    const std::pair<const char*,const char*> names[]={{"vertex","VERTEX"},{"tessellationControl","TESSELLATION_CONTROL"},{"tessellationEvaluation","TESSELLATION_EVALUATION"},{"geometry","GEOMETRY"},{"fragment","FRAGMENT"},{"compute","COMPUTE"}};
    info=Json::object();state=Json::object();
    for(const auto& [name,key]:names){
        const auto& program=stageProgram(binding,name);const auto* shader=shaderStage(program,name);if(!shader)continue;
        const auto id=shader->find("trace_shader");stages.push_back({id!=shader->end()&&id->is_number_unsigned()?id->get<uint64_t>():0,key,"main"});
        info["stagePrograms"][name]={{"program",program.value("trace_program",Json{})},{"source_available",!shader->value("source",std::string{}).empty()},{"source_reason",shader->value("source_reason",program.value("source_reason",std::string{}))}};
    }
    Json attributes=Json::array(),bindings=Json::array();std::set<std::string> seen;
    for(const auto& attribute:binding.value("attributes",Json::array())){
        const auto enabled=attribute.value("enabled",Json{});const bool stored=inspection::Enabled(enabled);
        const auto binding=attribute.value("binding",attribute.value("location",Json{}));
        std::string format=text(attribute.value("storage_type",Json{}))+" x"+text(attribute.value("components",Json{}));if(inspection::Enabled(attribute.value("normalized",Json{})))format+=" normalized";
        Json row{{"location",attribute.value("location",Json{})},{"binding",binding},{"format",format},{"offset",attribute.value("relative_offset",Json{})},{"source",enabled.is_null()?"Unknown":stored?"Buffer":"Constant"}};
        if(!enabled.is_null()&&!stored)row["value"]=attribute.value("constant_value",Json{}).dump();attributes.push_back(row);
        if(stored&&seen.insert(binding.dump()).second)bindings.push_back({{"binding",binding},{"stride",attribute.value("binding_stride",Json{})},{"divisor",attribute.value("binding_divisor",attribute.value("divisor",Json{}))},{"offset",attribute.value("binding_offset",Json{})}});
    }
    for(const auto& artifact:resources_)if(artifact.file.extension()==".bin"){
        const auto& metadata=artifact.metadata;std::string label=metadata.contains("binding")?text(metadata.at("binding")):"Unknown";
        if(artifact.role=="indexBuffer")label="Element";
        else if(metadata.value("category",std::string{})=="mesh")for(const auto& attribute:binding.value("attributes",Json::array()))if(attribute.value("location",Json{})==metadata.value("location",Json{})){label=text(attribute.value("binding",attribute.value("location",Json{})));break;}
        info["bufferBindings"][artifact.file.u8string()]=label;
    }
    info["pVertexInputState"]={{"pVertexAttributeDescriptions",attributes},{"pVertexBindingDescriptions",bindings}};
    info["pInputAssemblyState"]=glesState_.value("mesh",Json::object());
    for(const auto* field:{"attributes","buffers","post_vs","index_file","index_bytes"})info["pInputAssemblyState"].erase(field);
    info["pRasterizationState"]=glesState_.value("rasterizer",Json::object());
    info["pMultisampleState"]=glesState_.value("multisample",Json::object());
    info["pColorBlendState"]=glesState_.value("blend",Json::object());
    info["pDepthStencilState"]={{"depth",glesState_.value("depth",Json::object())},{"stencil",glesState_.value("stencil",Json::object())}};
    state["viewports"]=glesState_.value("viewport",Json{});state["scissors"]=glesState_.value("scissor",Json{});
    state["dynamic"]={{"call",glesState_.at("call")},{"context",binding.value("trace_context",Json{})},{"share_group",binding.value("share_group",Json{})},{"program",summary(binding)}};
}
bool Workspace::PrepareGlesShaderDocument(){
    const bool current=selectedExecution_>=0&&dumpExecution_==selectedExecution_&&!glesState_.empty();if(!current)return false;
    const auto& binding=glesState_.at("program");const auto& stages=binding.at("stages");
    Json identity=Json::array({binding.value("share_group",Json{}),binding.value("trace_context",Json{}),binding.value("trace_program",Json{}),binding.value("generation",Json{}),binding.value("link_call",Json{}),binding.value("trace_pipeline",Json{})});
    if(binding.contains("executables"))for(const auto& executable:binding.at("executables"))identity.push_back({executable.value("trace_program",Json{}),executable.value("generation",Json{}),executable.value("link_call",Json{})});
    const auto bindingKey=Sha256Text(capture_->fingerprint+identity.dump());
    if(glesShaderProgramKey_!=bindingKey){
        glesShaderProgramKey_=bindingKey;glesShaderDocumentKey_.clear();
        if(!shaderStage(binding,glesShaderStage_))glesShaderStage_=shaderStage(binding,"fragment")?"fragment":stages.empty()?std::string{}:stages.front().value("stage",std::string{});
    }
    const auto& program=stageProgram(binding,glesShaderStage_);const auto& effectiveBinding=glesState_.contains("effective_program")?glesState_.at("effective_program"):binding;const auto& effective=stageProgram(effectiveBinding,glesShaderStage_);
    const auto* shader=shaderStage(program,glesShaderStage_);const auto source=shader?shader->value("source",std::string{}):std::string{};
    glesShaderAssociatedSource_=shader&&shader->value("source_origin",std::string{})=="verified_application_cache";
    const auto packaged=shader?shader->value("packaged_source",source):source;
    const auto programKey=capture_->fingerprint+":"+text(program.value("share_group",Json{}))+":"+text(program.value("trace_program",Json{}))+":"+text(program.value("generation",Json{}))+":"+text(program.value("link_call",Json{}));
    const auto key=Sha256Text(source+glesShaderStage_+programKey);auto [entry,inserted]=glesShaderDocuments_.try_emplace(key);auto& document=entry->second;
    if(inserted)document={source,source,"","",programKey,glesShaderStage_};
    const bool changed=glesShaderDocumentKey_!=key;
    if(changed){
        glesShaderDocumentKey_=key;representation_=source.empty()?packaged.empty()?3:2:0;readOnly_=document.readOnly;
        glsl_=document.text;originalGlsl_=document.original;capturedSource_=packaged;exportedGlsl_.clear();originalAssembly_.clear();
        resetShaderScroll_=true;
    }
    const auto interfaceKey=key+":"+text(glesState_.at("call"))+":"+text(glesState_.value("replay_context",Json{}))+":"+Sha256Text(glesState_.value("shader_override",Json::object()).dump());
    if(glesShaderInterfaceKey_!=interfaceKey){
        glesShaderInterfaceKey_=interfaceKey;Json interface=Json::object();
        for(const auto* field:{"attributes","uniforms","uniform_blocks","storage_blocks","outputs"})interface[field]=effective.value(field,Json::array());
        assembly_=originalAssembly_=interface.dump(2);
        shaderMetadata_=Json{{"api",glesState_.at("api")},{"native_call",glesState_.at("call")},{"stage",glesShaderStage_},{"captured_program",summary(program)},{"effective_program",summary(effective)}}.dump(2);
    }
    shader_.stage=glesShaderStage_;shader_.entry="main";shader_.module=shader&&shader->contains("trace_shader")&&shader->at("trace_shader").is_number()?shader->at("trace_shader").get<uint64_t>():0;
    shaderPath_=capture_->source.u8string();shaderSelectionGeneration_=selectionGeneration_;
    glesShaderObjectLabel_="Program "+text(program.value("trace_program",Json{}));
    if(binding.value("binding_kind",std::string{})=="program_pipeline")glesShaderObjectLabel_+=" | Pipeline "+text(binding.value("trace_pipeline",Json{}));
    shaderEditLimitation_=source.empty()?shader?shader->value("source_reason",program.value("source_reason",std::string("No retained GLSL association"))):program.value("source_reason",std::string("No retained GLSL association")):
        program.value("separable",false)||binding.value("binding_kind",std::string{})=="program_pipeline"?"Separate-program GLSL inspection is available; stage replacement requires pipeline override support":"";
    if(changed){editor_.SetLanguageDefinition(representation_==0||representation_==2?GlslLanguage():SpirvLanguage());editor_.SetText(representation_==0?glsl_:representation_==2?capturedSource_:shaderMetadata_);}
    else if(representation_==0&&glsl_!=document.text){glsl_=document.text;editor_.SetText(glsl_);}
    const auto* vertex=shaderStage(program,"vertex");const auto* fragment=shaderStage(program,"fragment");
    if(shaderEditLimitation_.empty()&&(!vertex||!fragment||vertex->value("source",std::string{}).empty()||fragment->value("source",std::string{}).empty()||program.at("stages").size()!=2))shaderEditLimitation_="Native shader replacement currently needs the complete vertex/fragment source pair; other stages remain available for inspection";
    if (capture_->IsDesktopGl() && shaderEditLimitation_.empty() &&
        (!program.value("trace_program", uint64_t{0}) || !program.value("link_call", uint64_t{0})))
        shaderEditLimitation_ = "Shader replacement requires the recorded program link.";
    dirty_=document.text!=document.original;return true;
}
void Workspace::LoadGlesApplicationSources(){
    if(Busy()||CaptureSessionActive()||!capture_||!capture_->IsGles()||glesState_.empty())return;
    const auto program=glesState_.at("program");if(!program.contains("binary")||program.at("binary").is_null()){status_="The captured program has no binary identity for source association";return;}
    const auto capture=capture_;const auto binaries=GlesSourceBinaries(glesState_);const auto tools=tools_;const auto serial=androidSerial_;const auto generation=selectionGeneration_;
    const auto package=capture->header.value("replay_package",std::string{});const auto cacheRoot=settingsDir_/"gles-source-cache";
    Start("Loading application shader sources",[this,capture,binaries,tools,serial,generation,package,cacheRoot]{
        if(package.empty()||package.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._")!=std::string::npos||package.find("..")!=std::string::npos)throw std::runtime_error("A valid captured Android package is required for source discovery");
        const auto root=cacheRoot/package;if(std::filesystem::weakly_canonical(root).parent_path()!=std::filesystem::weakly_canonical(cacheRoot))throw std::runtime_error("Source cache escaped its owned package directory");std::filesystem::create_directories(root);const auto registry=root/"sources.json";Json files=Json::object();
        if(std::filesystem::is_regular_file(registry)){
            std::ifstream input(registry);const auto existing=Json::parse(input);
            if(existing.value("schema",std::string{})=="gfx-gles-source-cache/1"&&existing.value("package",std::string{})==package&&existing.contains("shader_database")){
                const auto program=std::filesystem::u8path(existing.at("path").get<std::string>()),database=std::filesystem::u8path(existing.at("shader_database").at("path").get<std::string>());
                if(std::filesystem::is_regular_file(program)&&std::filesystem::is_regular_file(database)&&CachedSha256File(program,&cancel_)==existing.at("sha256")&&CachedSha256File(database,&cancel_)==existing.at("shader_database").at("sha256"))files=existing;
            }
        }
        if(files.empty()){
            const auto target=ResolveReplayTarget(ReplayMode::Android,true,serial,tools.at("adb"),&cancel_);const AdbConnection adb{tools.at("adb"),target.serial,&cancel_};
            const auto external="/sdcard/Android/data/"+package+"/files/";
            auto paths=[](const std::string& text){std::vector<std::string> values;std::istringstream lines(text);std::string line;while(std::getline(lines,line)){if(!line.empty()&&line.back()=='\r')line.pop_back();if(!line.empty())values.push_back(line);}return values;};
            const auto programs=paths(adb.Shell({"find",external+"ProgramBinaryCache","-maxdepth","1","-type","f","-name","GLSL_*"}));
            const auto databases=paths(adb.Shell({"find",external+"UE4Game","-maxdepth","7","-type","f","-name","preloadshader.sqlite"}));
            if(programs.size()!=1||databases.size()!=1)throw std::runtime_error("No unique supported application shader cache was found; use the CLI source-cache importer for an explicit cache file");
            GlesCaptureOptions options;options.package=package;options.output=root;options.serial=target.serial;options.enabled=true;options.agent=std::filesystem::u8path(tools.at("gles_agent"));options.validator=std::filesystem::u8path(tools.at("apitrace"));
            options.jobId=Sha256Text(capture->fingerprint+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())).substr(0,16);
            files=CollectAndroidGlesProgramCache(adb,options,programs.front(),databases.front());
            // Keep one immutable raw data set per package. Materialized trace
            // companions remain independent of this bounded discovery cache.
            auto retain=[&](Json& entry,const char* suffix){const auto from=std::filesystem::u8path(entry.at("path").get<std::string>()),to=root/(entry.at("sha256").get<std::string>()+suffix);
                if(!std::filesystem::exists(to))std::filesystem::rename(from,to);else{if(CachedSha256File(to,&cancel_)!=entry.at("sha256"))throw std::runtime_error("Source cache content changed during publication");std::filesystem::remove(from);}entry["path"]=to.u8string();};
            retain(files,".pbc");retain(files["shader_database"],".sqlite");AtomicJson(registry,files);
            for(const auto& entry:std::filesystem::directory_iterator(root))if(entry.is_regular_file()&&!entry.is_symlink()&&(entry.path().extension()==".pbc"||entry.path().extension()==".sqlite")&&entry.path()!=std::filesystem::u8path(files.at("path").get<std::string>())&&entry.path()!=std::filesystem::u8path(files.at("shader_database").at("path").get<std::string>())&&entry.path().stem().u8string().size()==64)std::filesystem::remove(entry.path());
        }
        const auto association=ResolveGlesApplicationSourceBatch(std::filesystem::u8path(files.at("path").get<std::string>()),std::filesystem::u8path(files.at("shader_database").at("path").get<std::string>()),binaries,&cancel_);
        if(association.at("programs").empty())throw std::runtime_error("No exact captured program binaries matched the saved application source cache");
        AttachGlesProgramSourceBatch(*capture,association.at("programs"),&cancel_);WorkspaceResult result;result.selectionGeneration=generation;result.glesSourcesAttached=true;result.message="Persisted application GLSL for "+std::to_string(association.at("programs").size())+" matching programs; refreshing selected draw";return result;
    },JobKind::Shader);
}
void Workspace::CheckOpenGlShaderResult(const GlesReplayResult& result) {
    const auto report = result.pipeline.value("shader_override", Json::object());
    if (!report.value("success", false))
        throw std::runtime_error(report.value("error", std::string("Shader replacement requires the Inspector glretrace and a supported OpenGL draw.")));
}

void Workspace::EditGlShader(int operation){
    if(Busy()||CaptureSessionActive()||!capture_||selectedExecution_<0||dumpExecution_!=selectedExecution_)return;
    const auto found=glesShaderDocuments_.find(glesShaderDocumentKey_);if(found==glesShaderDocuments_.end())return;
    auto& document=found->second;
    if(operation!=2&&(representation_!=0||readOnly_||document.original.empty()||!shaderEditLimitation_.empty())){status_=shaderEditLimitation_.empty()?"Choose editable captured GLSL before compiling":shaderEditLimitation_;return;}
    if(operation!=2)document.text=editor_.GetText();
    const auto& program=glesState_.at("program");const auto call=glesState_.at("call").get<uint64_t>();
    const bool desktop = capture_->IsDesktopGl();
    Json request{{"schema",desktop ? "gfx-gl-shader-override/1" : "gfx-gles-shader-override/1"},
        {"call",call},{"trace_program",program.at("trace_program")},{"share_group",program.at("share_group")},{"stages",Json::object()}};
    const auto* identity = desktop ? "link_call" : "generation";
    request[identity] = program.at(identity);
    const auto requestKey=capture_->fingerprint+":"+std::to_string(call);const auto active=glesShaderRequests_.find(requestKey);
    if(active!=glesShaderRequests_.end())request["stages"]=active->second.at("stages");
    std::map<std::string,std::string> applied;
    if(operation==2){request["stages"].erase(document.stage);applied[glesShaderDocumentKey_]="";}
    else{if(operation==1&&document.compiled!=document.text)return;request["stages"][document.stage]=document.text;applied[glesShaderDocumentKey_]=document.text;}
    if(operation!=0){
        drawVisualization_=0;
        if(request.at("stages").empty())request=Json::object();
        if(desktop)ReplayOpenGlFrame(static_cast<uint32_t>(frame_),selectedExecution_,request,applied);
        else ReplayGlesFrame(0,selectedExecution_,request,applied);
        return;
    }
    request["compile_only"]=true;
    const auto capture=capture_;const auto tools=tools_;const auto serial=androidSerial_;const auto generation=selectionGeneration_;
    const auto key=glesShaderDocumentKey_,source=document.text;const auto selection=SelectGlesReplay(*capture,1,selectedExecution_);
    const auto replaySettings=GlesReplaySettings();
    Start(desktop ? "Compiling OpenGL shader" : "Compiling GLES shader on device",
          [this,capture,tools,serial,generation,key,source,selection,request,replaySettings,desktop]{
        const auto cache = sessionsDir_.parent_path()/"replay-cache";
        if (desktop) {
            CheckOpenGlShaderResult(ReplayOpenGlShaderOverride(*capture, selection, FindGlRetrace(tools.at("apitrace")), cache, request, &cancel_));
        } else {
            const auto target=ResolveReplayTarget(ReplayMode::Android,true,serial,tools.at("adb"),&cancel_);auto options=replaySettings;options.shaderOverride=request;
            ReplayGlesTraceAndroid(*capture,selection,{tools.at("adb"),target.serial,&cancel_},std::nullopt,
                std::filesystem::u8path(tools.at("gles_retrace")),cache,options);
        }
        WorkspaceResult result;result.selectionGeneration=generation;result.glesShaderCompile=true;result.glesShaderDocument=key;result.glesShaderCompiledText=source;
        result.message=desktop ? "OpenGL candidate compiled and linked. Apply replays the selected draw." :
            "GLES candidate compiled and linked on the replay device; Apply replays the selected draw.";
        return result;
    },JobKind::Compile);
}
}
