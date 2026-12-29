#include "analysis/d3d12_resources.h"
#include "analysis/depth_sample.h"
#include "core/image_io.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <set>
#include <stdexcept>

namespace gfx {
namespace {
struct Format {
    std::array<unsigned,4> bits{};
    unsigned count = 0, bytes = 0;
    std::string_view kind;
    bool bgra = false, opaque = false;
};
Format ParseFormat(std::string_view name) {
    if (name.substr(0,12) == "DXGI_FORMAT_") name.remove_prefix(12);
    const auto sep = name.find('_');
    if (sep == name.npos) return {};
    const auto layout = name.substr(0,sep), kind = name.substr(sep+1);
    if (kind != "UNORM" && kind != "UNORM_SRGB" && kind != "SNORM" && kind != "UINT" && kind != "SINT" && kind != "FLOAT") return {};
    Format f; f.kind = kind;
    f.bgra = layout == "B8G8R8A8" || layout == "B8G8R8X8";
    f.opaque = layout == "B8G8R8X8";
    if (!f.bgra && (layout.empty() || layout.front() != 'R')) return {};
    const auto channels = f.bgra ? "BGRA" : "RGBA";
    unsigned total = 0;
    for (size_t n=0; n<layout.size();) {
        if (f.count == 4 || (layout[n] != channels[f.count] && !(f.opaque && f.count == 3 && layout[n] == 'X'))) return {};
        ++n;
        unsigned bits=0;
        while (n<layout.size() && layout[n]>='0' && layout[n]<='9') {
            bits=bits*10+unsigned(layout[n++]-'0'); if(bits>32)return {};
        }
        if (!bits) return {};
        if (kind == "FLOAT" && bits != 16 && bits != 32 && layout != "R11G11B10") return {};
        f.bits[f.count++]=bits; total+=bits;
    }
    if (total%8 || !total) return {};
    f.bytes=total/8;
    return f;
}
uint32_t Bits(const uint8_t* p,unsigned offset,unsigned count) {
    uint64_t value=0;
    for(unsigned i=0;i<(offset%8+count+7)/8;++i) value|=uint64_t(p[offset/8+i])<<(i*8);
    return uint32_t((value>>(offset%8)) & ((uint64_t{1}<<count)-1));
}
float SmallFloat(uint32_t raw,unsigned mantissa,bool sign) {
    const auto exp=(raw>>mantissa)&31u, frac=raw&((1u<<mantissa)-1);
    float value;
    if(exp==31)value=frac?std::numeric_limits<float>::quiet_NaN():std::numeric_limits<float>::infinity();
    else value=std::ldexp(float(frac)/(1u<<mantissa)+(exp?1.0f:0.0f),exp?int(exp)-15:-14);
    return sign && (raw>>(mantissa+5)) ? -value : value;
}
std::array<float,4> Decode(const uint8_t* p,const Format& f,bool display) {
    std::array<float,4> rgba{0,0,0,1}; unsigned offset=0;
    for(unsigned i=0;i<f.count;++i){
        const auto bits=f.bits[i], raw=Bits(p,offset,bits); offset+=bits;
        const auto max=(uint64_t{1}<<bits)-1;
        const auto signedMax=(uint64_t{1}<<(bits-1))-1;
        const auto signedValue=int64_t(raw)-(raw & (uint64_t{1}<<(bits-1)) ? int64_t(max+1) : 0);
        float v=0;
        if(f.kind=="FLOAT") {
            if(bits==32)std::memcpy(&v,&raw,sizeof(v));
            else v=SmallFloat(raw,bits==16?10:bits-5,bits==16);
        } else if(f.kind=="UNORM" || f.kind=="UNORM_SRGB") v=float(double(raw)/max);
        else if(f.kind=="SNORM") v=signedMax?std::max(-1.0f,float(double(signedValue)/signedMax)):float(signedValue);
        else if(f.kind=="SINT") v=display&&signedMax?float(double(signedValue)/signedMax):float(signedValue);
        else v=display?float(double(raw)/max):float(raw);
        if(display&&(f.kind=="SNORM"||f.kind=="SINT"))v=v*.5f+.5f;
        rgba[f.bgra&&i<3?2-i:i]=v;
    }
    if(f.opaque)rgba[3]=1;
    return rgba;
}
uint64_t Number(const Json& j, const char* key, uint64_t fallback=0) {
    const auto it=j.find(key);
    if(it==j.end())return fallback;
    if(it->is_number_unsigned())return it->get<uint64_t>();
    if(it->is_number_integer()&&it->get<int64_t>()>=0)return it->get<uint64_t>();
    if(it->is_string()){
        const auto& text=it->get_ref<const std::string&>();
        if(!text.empty()&&text.find_first_not_of("0123456789")==std::string::npos){size_t n=0;auto v=std::stoull(text,&n);if(n==text.size())return v;}
    }
    throw std::runtime_error(std::string("Invalid D3D12 dump field: ")+key);
}
const Json& Record(const Json& doc,const char* key) {
    const Json* found=nullptr;
    if(doc.is_array())for(const auto& entry:doc)if(entry.is_object()&&entry.contains(key)){
        if(found)throw std::runtime_error(std::string("Duplicate D3D12 dump record: ")+key);
        found=&entry.at(key);
    }
    if(!found||!found->is_object())throw std::runtime_error(std::string("Missing D3D12 dump record: ")+key);
    return *found;
}
std::string DisplayImage(const std::filesystem::path& raw, const std::filesystem::path& png, Json& metadata,
                         const std::atomic_bool* cancel) {
    const auto format=metadata.value("format",std::string{});
    const auto depth=metadata.value("aspect",std::string{})=="DEPTH";
    const auto width=Number(metadata,"width"),height=Number(metadata,"height"),pitch=Number(metadata,"row_pitch");
    const auto f=ParseFormat(format);
    // Multi-plane depth/stencil requires plane-specific packing and stays raw.
    const auto element=depth?(format=="DXGI_FORMAT_D16_UNORM"?2u:format=="DXGI_FORMAT_D32_FLOAT"?4u:0u):f.bytes;
    if(!element || Number(metadata,"depth",1)!=1 || !width || !height || width>16384 || height>16384 || width*height>UINT64_C(33554432))
        return "DXGI format or copy footprint is not supported for display";
    const auto row=width*element;
    const auto size=std::filesystem::file_size(raw);
    if(pitch<row || size<row || (height-1)>(size-row)/pitch)
        return "The subresource byte length does not match its row pitch and extent";
    std::ifstream in(raw,std::ios::binary);
    Image image{uint32_t(width),uint32_t(height),std::vector<uint8_t>(size_t(width*height*4))};
    std::vector<uint8_t> bytes(static_cast<size_t>(row));
    std::ofstream native;
    if(depth)native.open(std::filesystem::u8path(png.u8string()+".depth.bin"),std::ios::binary);
    for(uint64_t y=0;y<height;++y){
        if(cancel&&cancel->load())throw std::runtime_error("D3D12 resource translation cancelled");
        in.seekg(static_cast<std::streamoff>(y*pitch));
        if(!in.read(reinterpret_cast<char*>(bytes.data()),bytes.size()))throw std::runtime_error("Short D3D12 resource row");
        if(depth && !native.write(reinterpret_cast<const char*>(bytes.data()),bytes.size()))throw std::runtime_error("Could not write native depth samples");
        for(uint64_t x=0;x<width;++x){
            const auto p=bytes.data()+x*element;
            auto v=Decode(p,f,true);
            if(depth){const auto z=DecodeDepthSample(p,format);v={z,z,z,1};}
            for(unsigned c=0;c<4;++c)image.rgba[(y*width+x)*4+c]=std::isnan(v[c])?0:uint8_t(std::clamp(v[c],0.0f,1.0f)*255.0f+0.5f);
        }
    }
    if(depth){native.close();if(!native)throw std::runtime_error("Could not finish native depth samples");}
    WritePng(png,image);
    return {};
}
}
DxgiElement DescribeDxgiElement(std::string_view format) {const auto f=ParseFormat(format);return {f.bytes,f.count};}
std::array<float,4> DecodeDxgiElement(const uint8_t* bytes,std::string_view format,bool display) {
    const auto f=ParseFormat(format);if(!f.bytes)throw std::runtime_error("Unsupported DXGI element format: "+std::string(format));return Decode(bytes,f,display);
}
std::vector<ResourceArtifact> ReadD3D12Resources(const std::filesystem::path& report,const Json& selector,const std::atomic_bool* cancel) {
    namespace fs=std::filesystem;
    std::ifstream input(report,std::ios::binary);
    if(!input)throw std::runtime_error("D3D12 replay returned no resource dump: "+report.u8string());
    if(std::filesystem::file_size(report)>64*1024*1024)throw std::runtime_error("D3D12 resource metadata exceeds the 64 MiB limit");
    const auto document=Json::parse(input);
    const auto& echo=Record(document,"header").at("dumpResourcesOptions");
    const auto& call=Record(document,"draw_call");
    for(const char* key:{"submit","command","draw_call"})if(Number(echo,key,UINT64_MAX)!=Number(selector,key)||!selector.contains(key))
        throw std::runtime_error("D3D12 dump selector did not match the selected execution");
    for(const char* key:{"block_index","execute_block_index"})if(Number(call,key,UINT64_MAX)!=Number(selector,key)||!selector.contains(key))
        throw std::runtime_error("D3D12 dump block identities did not match the selected execution");
    const auto root=report.parent_path();
    std::vector<ResourceArtifact> assets;
    std::set<fs::path> files;
    auto add=[&](const Json& res,const char* role,Json metadata){
        if(!res.is_object()||!res.contains("subs"))return;
        if(!res.at("subs").is_array())throw std::runtime_error("D3D12 subresource metadata must be an array");
        const auto id=Number(res,"res_id");
        const auto dim=res.value("dimension",std::string{});
        const bool buffer=dim=="D3D12_RESOURCE_DIMENSION_BUFFER" ||
            (dim.empty() && (res.contains("buffer_location")||res.contains("size_in_bytes")));
        metadata[buffer?"bufferId":"imageId"]=id;
        metadata["resource_id"]=id;
        metadata["heap_id"]=Number(res,"heap_id");metadata["heap_index"]=Number(res,"heap_index");
        metadata["resource_format"]=res.value("format",std::string{});
        if(res.contains("buffer_location"))metadata["buffer_location"]=Number(res,"buffer_location");
        if(res.contains("view_size"))metadata["view_size"]=Number(res,"view_size");
        if(res.contains("stride_in_bytes"))metadata["stride"]=Number(res,"stride_in_bytes");
        if(res.contains("index_format"))metadata["index_format"]=res.at("index_format");
        if(buffer) {
            metadata["allocation_bytes"]=Number(res,"size_in_bytes");
            metadata["format"]=res.value("index_format",res.value("view_format",res.value("format",std::string{})));
            if(!res.contains("view_size") && metadata.contains("root_parameter") && !metadata.contains("descriptor_index"))
                metadata["range_semantics"]="resource tail from root GPU address; no explicit view length recorded";
        }
        const auto mips=std::max<uint64_t>(1,Number(res,"mip_levels",1));
        const auto layers=std::max<uint64_t>(1,Number(res,"array_size",1));
        for(const auto& sub:res.at("subs")){
            if(cancel&&cancel->load())throw std::runtime_error("D3D12 resource translation cancelled");
            if(!sub.is_object()||!sub.contains("file"))continue;
            const auto filename=fs::u8path(sub.at("file").get<std::string>());
            const auto path=root/filename;
            if(filename.empty()||filename!=filename.filename()||filename.extension()!=".bin"||fs::symlink_status(path).type()!=fs::file_type::regular)
                throw std::runtime_error("Invalid D3D12 resource data path");
            if(!files.insert(path).second)throw std::runtime_error("Two D3D12 bindings name the same resource data file");
            const auto size=Number(sub,"size"), offset=Number(sub,"offset");
            if(!size||fs::file_size(path)!=size)throw std::runtime_error("D3D12 resource file length differs from the dump descriptor: "+filename.u8string());
            auto m=metadata;
            const auto index=Number(sub,"index");
            m["api"]="d3d12";m["raw_file"]=path.u8string();m["size"]=size;m["offset"]=offset;m["subresource_index"]=index;
            m["dump_position"]="post_draw";
            auto display=path;
            if(!buffer){
                auto footprint=sub.value("format",res.value("format",std::string{}));
                auto format=footprint;
                const auto viewFormat=res.value("view_format",std::string{});
                if(footprint.find("TYPELESS")!=std::string::npos&&!viewFormat.empty()&&viewFormat!="DXGI_FORMAT_UNKNOWN")format=viewFormat;
                if(m.value("aspect","")=="DEPTH"&&!viewFormat.empty()&&viewFormat!="DXGI_FORMAT_UNKNOWN")format=viewFormat;
                if(!viewFormat.empty())m["view_format"]=viewFormat;
                m["copy_format"]=footprint; m["format"]=format;
                for(const auto* key:{"width","height","depth","row_pitch"})m[key]=Number(sub,key,Number(res,key));
                m["dimensions"]={m["width"],m["height"],m["depth"]};m["mipLevel"]=index%mips;m["arrayLayer"]=(index/mips)%layers;
                m["mipLevels"]=mips;m["arrayLayers"]=layers;
                auto png=path;png.replace_extension(".png");
                const auto copy=ParseFormat(footprint), view=ParseFormat(viewFormat.empty()?format:viewFormat);
                std::string reason;
                if(index/mips/layers || Number(res,"sample_count",1)!=1 || (copy.bytes && view.bytes && copy.bits!=view.bits))reason="Unsupported plane, samples, or incompatible view and copy formats";
                else reason=DisplayImage(path,png,m,cancel);
                if(reason.empty()){
                    display=png;m["display_status"]="available";
                    if(m.value("aspect","")=="DEPTH")m["readback_format"]=format;
                }
                else {m["display_status"]="unavailable";m["display_reason"]=reason;}
            }
            assets.push_back({display,size,role,std::move(m)});
        }
    };
    for(const auto& res:call.value("render_target_views",Json::array()))if(res.is_object()){
        Json m{{"category","output"},{"aspect","COLOR"}};
        if(res.contains("attachment_slot"))m["location"]=Number(res,"attachment_slot");
        add(res,"colorAttachment",std::move(m));
    }
    if(call.contains("depth_stencil_view"))add(call.at("depth_stencil_view"),"depthAttachment",{{"category","output"},{"aspect","DEPTH"}});
    for(const auto& res:call.value("vertices",Json::array()))if(res.is_object()){
        Json m{{"category","mesh"}};
        if(res.contains("input_slot"))m["vertexBufferBinding"]=Number(res,"input_slot");
        add(res,"vertexBuffer",std::move(m));
    }
    if(call.contains("index"))add(call.at("index"),"indexBuffer",{{"category","mesh"}});
    for(const std::string stage:{"graphics","compute"})for(const auto& param:call.value(stage+"_root_parameters",Json::array()))if(param.is_object()){
        Json rootMeta{{"category","input"},{"stage",stage},{"root_parameter",Number(param,"root_parameter_index")}};
        auto bound=[&](const Json& res,Json m,const std::string& fallback){
            if(!res.is_object())return;
            const auto type=res.value("descriptor_type",fallback);
            m["type"]=type;
            m["access"]=type.find("UAV")==std::string::npos?"read":"read_write";
            add(res,"rootParameter",std::move(m));
        };
        if(param.contains("subs"))bound(param,rootMeta,param.value("cmd_bind_type",std::string{}));
        for(const auto& range:param.value("tables",Json::array()))if(range.is_object()){
            auto table=rootMeta;
            if(range.contains("range_index"))table["descriptor_range"]=Number(range,"range_index");
            for(const auto& res:range.value("descs",Json::array()))if(res.is_object()){
                auto slot=table;
                if(res.contains("descriptor_index"))slot["descriptor_index"]=Number(res,"descriptor_index");
                bound(res,std::move(slot),range.value("range_type",std::string{}));
            }
        }
        for(const auto& res:param.value("descs",Json::array()))if(res.is_object()){
            auto slot=rootMeta;
            if(res.contains("descriptor_index"))slot["descriptor_index"]=Number(res,"descriptor_index");
            bound(res,std::move(slot),param.value("cmd_bind_type",std::string{}));
        }
    }
    for(const auto* key:{"execute_indirect_arguments","execute_indirect_counts"})if(call.contains(key))add(call.at(key),key,{{"category","input"}});
    return assets;
}
} // namespace gfx
