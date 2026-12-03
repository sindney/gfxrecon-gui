// Retain allocation dimensions from genuine replayed calls. In particular,
// Adreno can alias undefined immutable cube mip queries to another face.
#include "gfx_gles_state.hpp"
#include "gfx_gles_checkpoint.hpp"
#include "glproc.hpp"
#include "trace_model.hpp"
#include <algorithm>
#include <array>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>
unsigned gfxGlesMappedTexture(unsigned original);
namespace gfxgles {
namespace {
using Json=nlohmann::json;using Dimensions=std::array<int,3>;
struct Allocation{GLenum target=0;bool truncated=false;std::map<std::pair<unsigned,int>,Dimensions> levels;};
using Key=std::pair<unsigned long long,GLuint>;
std::map<Key,Allocation> objects;size_t records=0;constexpr size_t maxObjects=65536,maxRecords=262144;
enum Kind{Unknown,Ignore,Gen,Delete,Storage2,Storage3,Image2,Image3,Copy2,Generate};
Kind kind(const trace::Call& call){
    static std::vector<Kind> cache;const auto id=call.sig->id;if(id<65536){if(id>=cache.size())cache.resize(id+1,Unknown);if(cache[id]!=Unknown)return cache[id];}
    const std::string name=call.name();Kind result=Ignore;
    if(name=="glGenTextures")result=Gen;else if(name=="glDeleteTextures")result=Delete;
    else if(name=="glTexStorage2D"||name=="glTexStorage2DEXT")result=Storage2;
    else if(name=="glTexStorage3D"||name=="glTexStorage3DEXT")result=Storage3;
    else if(name=="glTexImage2D"||name=="glCompressedTexImage2D")result=Image2;
    else if(name=="glTexImage3D"||name=="glTexImage3DOES"||name=="glCompressedTexImage3D"||name=="glCompressedTexImage3DOES")result=Image3;
    else if(name=="glCopyTexImage2D")result=Copy2;
    else if(name=="glGenerateMipmap"||name=="glGenerateMipmapOES")result=Generate;
    if(id<65536)cache[id]=result;return result;
}
void erase(const Key& key){const auto old=objects.find(key);if(old!=objects.end()){records-=old->second.levels.size();objects.erase(old);}}
void save(Allocation& object,unsigned face,int level,Dimensions size){
    if(object.truncated)return;const auto key=std::make_pair(face,level);
    if(!object.levels.count(key)&&records>=maxRecords){records-=object.levels.size();object.levels.clear();object.truncated=true;return;}
    if(!object.levels.count(key))++records;object.levels[key]=size;
}
int number(const trace::Call& call,size_t argument){return argument<call.args.size()?int(call.arg(unsigned(argument)).toSInt()):0;}
Dimensions query(GLenum target,int level){Dimensions size{0,0,1};glGetTexLevelParameteriv(target,level,GL_TEXTURE_WIDTH,&size[0]);glGetTexLevelParameteriv(target,level,GL_TEXTURE_HEIGHT,&size[1]);
    if(target==GL_TEXTURE_3D||target==GL_TEXTURE_2D_ARRAY)glGetTexLevelParameteriv(target,level,GL_TEXTURE_DEPTH,&size[2]);return size;}
}
void observeTextureAllocation(const trace::Call& call){
    static const bool enabled=checkpointTracking()||(std::getenv("GFX_GLES_OUTPUT")&&(!std::getenv("GFX_GLES_RESOURCES")||std::string(std::getenv("GFX_GLES_RESOURCES"))!="0"));if(!enabled)return;const auto op=kind(call);if(op==Ignore)return;
    const auto group=checkpointTracking()?checkpointShareGroup(call.thread_id):recordedShareGroup(call.thread_id);if(!group)return;
    if(op==Gen||op==Delete){const auto* names=call.arg(1).toArray();if(!names)return;
        for(size_t i=0;i<std::min<size_t>(names->values.size(),std::max(number(call,0),0));++i){const auto native=gfxGlesMappedTexture(unsigned((*names)[i].toUInt()));erase({group,native});}
        return;
    }
    auto target=GLenum(number(call,0));const bool cube=target>=GL_TEXTURE_CUBE_MAP_POSITIVE_X&&target<=GL_TEXTURE_CUBE_MAP_NEGATIVE_Z;
    const unsigned face=cube?target-GL_TEXTURE_CUBE_MAP_POSITIVE_X:0;const auto bindTarget=cube?GL_TEXTURE_CUBE_MAP:target;
    GLenum binding=bindTarget==GL_TEXTURE_2D?GL_TEXTURE_BINDING_2D:bindTarget==GL_TEXTURE_2D_ARRAY?GL_TEXTURE_BINDING_2D_ARRAY:bindTarget==GL_TEXTURE_CUBE_MAP?GL_TEXTURE_BINDING_CUBE_MAP:bindTarget==GL_TEXTURE_3D?GL_TEXTURE_BINDING_3D:0;
    if(!binding)return;GLint native=0;glGetIntegerv(binding,&native);if(!native)return;const Key key{group,GLuint(native)};
    auto entry=objects.find(key);if(entry==objects.end()){if(objects.size()>=maxObjects)return;entry=objects.emplace(key,Allocation{}).first;}auto& object=entry->second;object.target=bindTarget;
    if(op==Storage2||op==Storage3){
        const int count=number(call,1),width=number(call,3),height=number(call,4),depth=op==Storage3?number(call,5):1;GLint immutable=0;glGetTexParameteriv(bindTarget,GL_TEXTURE_IMMUTABLE_LEVELS,&immutable);
        if(count<1||count>32||immutable!=count||width<1||height<1||depth<1)return;
        records-=object.levels.size();object.levels.clear();object.truncated=false;
        for(unsigned side=0;side<(bindTarget==GL_TEXTURE_CUBE_MAP?6u:1u);++side)for(int level=0;level<count;++level)
            save(object,side,level,{std::max(width>>level,1),std::max(height>>level,1),bindTarget==GL_TEXTURE_3D?std::max(depth>>level,1):depth});
        return;
    }
    if(op==Generate){
        GLint base=0,maximum=0;glGetTexParameteriv(bindTarget,GL_TEXTURE_BASE_LEVEL,&base);glGetTexParameteriv(bindTarget,GL_TEXTURE_MAX_LEVEL,&maximum);
        if(base<0||base>=32)return;const auto source=query(bindTarget==GL_TEXTURE_CUBE_MAP?GL_TEXTURE_CUBE_MAP_POSITIVE_X:bindTarget,base);
        if(source[0]<1||source[1]<1||source[2]<1)return;
        auto largest=std::max(source[0],source[1]);if(bindTarget==GL_TEXTURE_3D)largest=std::max(largest,source[2]);int final=base;while(largest>1&&final<31){largest>>=1;++final;}
        for(unsigned side=0;side<(bindTarget==GL_TEXTURE_CUBE_MAP?6u:1u);++side)for(int level=base+1;level<=std::min(final,maximum);++level){
            const auto shift=level-base;Dimensions expected{std::max(source[0]>>shift,1),std::max(source[1]>>shift,1),bindTarget==GL_TEXTURE_3D?std::max(source[2]>>shift,1):source[2]};
            if(query(bindTarget==GL_TEXTURE_CUBE_MAP?GL_TEXTURE_CUBE_MAP_POSITIVE_X+side:bindTarget,level)==expected)save(object,side,level,expected);
        }return;
    }
    const int level=number(call,1);Dimensions expected{number(call,op==Copy2?5:3),number(call,op==Copy2?6:4),op==Image3?number(call,5):1};
    if(level<0||level>=32||expected[0]<0||expected[1]<0||expected[2]<0)return;
    if(query(target,level)==expected){
        if(!expected[0]||!expected[1]||!expected[2]){const auto found=object.levels.find({face,level});if(found!=object.levels.end()){object.levels.erase(found);--records;}}
        else save(object,face,level,expected);
    }
}
unsigned recordedTextureTarget(unsigned long long group,unsigned object){const auto found=objects.find({group,object});return found==objects.end()?0:found->second.target;}
Json recordedTextureLevels(unsigned long long group,unsigned object,unsigned target,unsigned face){
    const auto found=objects.find({group,object});if(found==objects.end()||found->second.target!=target||found->second.truncated||found->second.levels.empty())return Json::object();
    Json result=Json::object();for(const auto& [key,size]:found->second.levels)if(key.first==face)result[std::to_string(key.second)]=size;
    return result;
}
}
