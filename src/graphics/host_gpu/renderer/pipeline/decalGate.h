#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <vector>

// Условие PC 3664/3712 относится только к PC 3872 этой программы.
// Не менять общую таблицу, её поля и переводы уже записанных команд.
namespace Libs::Graphics::DecalGate {
constexpr uint64_t Shader=0x4fab2cafb35c98f9ull;
constexpr uint32_t Row=1016, Header=160, Extent=544+256*32;
struct Key {
    uint64_t hash,table,base,bytes;
    uint32_t image,mapping,stride,pc;
    bool r128,write;
    bool Matches() const {
        return hash==Shader && table && !(table&3) && table<=(1ull<<48)-Extent &&
               base==table+544 && bytes==8192 && image==8 && mapping==317 &&
               stride==8 && pc==3872 && !r128 && !write;
    }
};
inline bool On() {
    static const bool on=[] {
        const auto* v=std::getenv("KYTY_TEST_DECAL_EMPTY");
        // OVG31 включён по умолчанию. Только явный ноль отключает его для контрольного прогона.
        const bool enabled=!v || std::strcmp(v,"0")!=0;
        std::fprintf(stderr,"OVG31_DECAL_GATE enabled=%d source=%s\n",int(enabled),
                     !enabled ? "off" : (v && std::strcmp(v,"1")==0 ? "env" : "default"));
        return enabled;
    }();
    return on;
}
struct Range {
    uint64_t addr=0,bytes=0;
    bool Valid() const {
        return addr && !(addr&3) && bytes && !(bytes&3) && bytes<=65536 && addr<=(1ull<<48)-bytes;
    }
};
struct Proof {
    uint64_t generation=0,table=0;
    Range mat,idx;
    std::array<uint32_t,Header/4> head{};
    std::vector<uint32_t> materials,ids;
    bool accepted=false;
};
enum Decision { Closed, Layout, Snapshot, Busy, Read, Index, Active, Changed, Source };
inline Decision Classify(const std::vector<uint32_t>& materials,const std::vector<uint32_t>& ids) {
    if(materials.empty() || materials.size()%(Row/4) || ids.empty())return Layout;
    const auto count=materials.size()/(Row/4);
    // Вне границ и при риске переполнения не полагаемся на чтение нуля.
    for(uint32_t i:ids)if(i>=count)return Index;
    for(size_t j=128/4;j<materials.size();j+=Row/4)if(materials[j]&(1u<<21))return Active;
    return Closed;
}
template<class Raw>
inline bool Decode(const uint32_t* words,Range& dst,bool mat) {
    Raw v{};
    std::copy_n(words,4,v.fields);
    dst={v.Base48(),v.GetSize()};
    return v.Type()==0 && !v.SwizzleEnabled() && !v.AddTid() && dst.Valid() &&
           (mat ? v.Stride()==Row && dst.bytes%Row==0 : (v.Stride()==4 || v.Stride()==0));
}
template<class Data,class Raw>
Decision Inspect(Data& io,const Key& key,Proof& p) {
    if(!key.Matches())return Layout;
    p.generation=io.Generation();
    p.table=key.table;
    if(!io.Clean({p.table,Header}))return Busy;
    if(!io.Read({p.table,Header},p.head.data()))return Read;
    if(!Decode<Raw>(p.head.data(),p.mat,true) || !Decode<Raw>(p.head.data()+36,p.idx,false))return Layout;
    if(!io.Matches(2,p.head.data()) || !io.Matches(1,p.head.data()+36))return Snapshot;
    if(!io.Clean(p.mat) || !io.Clean(p.idx))return Busy;
    p.materials.resize(p.mat.bytes/4);
    p.ids.resize(p.idx.bytes/4);
    if(!io.Read(p.mat,p.materials.data()) || !io.Read(p.idx,p.ids.data()))return Read;
    const auto status=Classify(p.materials,p.ids);
    if(status!=Closed)return status;
    return p.generation==io.Generation()?Closed:Changed;
}
template<class Data>
Decision Confirm(Data& io,const Proof& p) {
    if(!io.Bound(1,p.idx) || !io.Bound(2,p.mat))return Source;
    const Range h{p.table,Header};
    if(p.generation!=io.Generation() || !io.Clean(h) || !io.Clean(p.mat) || !io.Clean(p.idx))return Changed;
    std::vector<uint32_t> temp(std::max<uint64_t>({p.mat.bytes,p.idx.bytes,Header})/4);
    auto equal=[&](Range r,const uint32_t* ref) {
        return io.Read(r,temp.data()) && std::memcmp(temp.data(),ref,r.bytes)==0;
    };
    return equal(p.idx,p.ids.data()) && equal(p.mat,p.materials.data()) && equal(h,p.head.data()) &&
           p.generation==io.Generation() && io.Clean(h) && io.Clean(p.mat) && io.Clean(p.idx) ? Closed : Changed;
}
// Область действия ограничена одним PrepareBindings, в том числе при вложенных вызовах.
struct Scope {
    inline static thread_local Scope* current=nullptr;
    const void* owner;
    Proof& proof;
    Scope* prev;
    Scope(const void* ptr,Proof& p):owner(ptr),proof(p),prev(current){current=this;}
    ~Scope(){current=prev;}
    Scope(const Scope&)=delete;
};
#ifndef OVG_STANDALONE
template<class Runtime,class Prepared,class Cache>
struct Inputs {
    const Runtime& rt;
    const Prepared& bound;
    Cache& cache;
    uint64_t Generation() const {return Libs::LibKernel::Memory::RangesGeneration();}
    bool Clean(Range r) const {
        return !cache.HasGpuDirtyBytes(r.addr,r.bytes) && !cache.HasPendingReadback(r.addr,r.bytes);
    }
    bool Read(Range r,void* out) const {
        return Libs::LibKernel::Memory::TryReadBacking(r.addr,out,r.bytes);
    }
    bool Matches(unsigned slot,const uint32_t* w) const {
        const auto& buf=rt.program->info.buffers;
        const auto& desc=rt.resources->buffers;
        unsigned found=0;
        for(size_t i=0;i<buf.size();++i)if(buf[i].descriptor_index==slot){
            if(i>=desc.size() || buf[i].written || desc[i].dword_count!=4 ||
               !std::equal(w,w+4,desc[i].dwords.begin()))return false;
            ++found;
        }
        return found==1;
    }
    bool Bound(unsigned i,Range r) const {
        return i<bound.buffer_sources.size() && bound.buffer_sources[i].address==r.addr &&
               bound.buffer_sources[i].size==r.bytes;
    }
};
#endif
}
