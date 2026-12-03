#pragma once
#include <nlohmann/json.hpp>
#include <cstdint>
#include <map>
#include <set>
#include <string>

namespace gfxgles {
// Bounded preparation inventory. Deliberately has no "complete checkpoint"
// output: observed calls cannot prove that all live GPU storage was serialized.
class CheckpointAudit {
    struct Entry { uint64_t count=0,first=0,last=0; };
    std::map<std::string,Entry> functions_;
    std::set<unsigned> threads_;
    uint64_t count_=0,first_=0,last_=0,unlisted_=0;
public:
    void observe(const char* function,uint64_t call,unsigned thread) {
        if(!count_)first_=call;++count_;last_=call;
        if(threads_.size()<1024)threads_.insert(thread);
        auto entry=functions_.find(function);
        if(entry==functions_.end()){
            if(functions_.size()>=2048){++unlisted_;return;}
            entry=functions_.emplace(function,Entry{0,call,call}).first;
        }
        ++entry->second.count;entry->second.last=call;
    }
    nlohmann::json before(uint64_t call,unsigned thread)const {
        using Json=nlohmann::json;
        Json result{{"schema","gfx-gles-checkpoint-audit/1"},{"status","inventory_only"},{"restorable",false},
            {"boundary",{{"before_call",call},{"thread",thread}}},{"prefix_calls",count_},
            {"first_observed_call",count_?Json(first_):Json(nullptr)},{"last_observed_call",count_?Json(last_):Json(nullptr)},
            {"observed_thread_count",threads_.size()},{"unlisted_calls",unlisted_},
            {"inventory_complete",unlisted_==0&&threads_.size()<1024&&(!count_||last_<call)},
            {"functions",Json::object()},{"coverage",Json::object()},
            {"fallback","full_history"},
            {"reasons",{"Exact contents of all live objects are not serialized", "Other-context and external/persistent aliases are not proven", "No fresh-process restore has been validated"}}};
        for(const auto& [name,entry]:functions_)result["functions"][name]={{"calls",entry.count},{"first_call",entry.first},{"last_call",entry.last}};
        for(const char* name:{"contexts","object_identities","buffers","textures","renderbuffers","framebuffers","vertex_arrays","samplers","programs","program_pipelines","fixed_state","queries_feedback","synchronization","replay_metadata"})
            result["coverage"][name]={{"complete",false},{"representation","not_serialized"}};
        return result;
    }
};
}
