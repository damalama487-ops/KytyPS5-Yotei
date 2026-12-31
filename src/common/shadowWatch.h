// SPDX-License-Identifier: GPL-2.0-only
// Наблюдатель с независимым учётом записей. Не исправляет данные игры.
#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>
#ifndef SW_UNIT
#include "common/r3Diagnostics.h"
#include "common/vramAnomalyLog.h"
#endif

namespace ShadowWatch {
using U = uint64_t;
enum Kind : unsigned { Quiet, Manual, Direct, Alias, Depth, Overflow, Dwb, Stale, Io };
inline const char* name(Kind k) {
    constexpr const char* labels[]={"QUIET","MANUAL","DIRECT_CONFLICT","ALIAS_STALE","DEPTH_MISMATCH",
                                    "DCC_OVERFLOW","DWB_MISSED","DCC_STALE","SAVE_FAILED"};
    return labels[k];
}
inline bool red(Kind k) {return k==Overflow || k==Dwb || k==Stale;}
inline bool flag(const char* key) {
    const char* value=std::getenv(key);
    return value && std::strcmp(value,"1")==0;
}
inline const bool enabled=flag("KYTY_SHADOW_WATCH");
inline const bool trial=enabled && flag("KYTY_SHADOW_WATCH_TEST");
inline std::atomic<bool> running{true};
inline bool on() {return enabled && running.load(std::memory_order_relaxed);}
inline std::atomic<Kind> lamp{Quiet}, pending{Quiet};
inline std::atomic<uint32_t> frame{},until{},seen{};
inline std::atomic<bool> manual{};
inline std::atomic<unsigned> hdr_hit{~0u};
inline thread_local U observed=0;
inline std::atomic<U> dwbHits{};
inline std::atomic<bool> expectObserver{};
inline U stamp() {
#ifdef SW_UNIT
    return std::chrono::steady_clock::now().time_since_epoch().count();
#else
    return Common::R3Diag::NowQpc();
#endif
}
struct Event {
    U time,shader,serial,submit,pipeline,address,bytes,info,aux;
    uint32_t f;
    const char* tag;
};
inline Event make(const char* tag,U a=0,U b=0,U c=0,U d=0,U shader=0) {
    U serial=0,submit=0,pipeline=0;
#ifndef SW_UNIT
    const auto cmd=Common::VramAnomaly::CurrentCommand();
    serial=cmd.serial; submit=cmd.submit; pipeline=cmd.pipeline;
    if(!shader)shader=Common::VramAnomaly::CurrentContext().shader_hash;
#endif
    return {stamp(),shader,serial,submit,pipeline,a,b,c,d,frame.load(std::memory_order_relaxed),tag};
}
struct History {
    std::mutex lock;
    std::array<Event,8192> ring{};
    U cursor=0;
    void append(Event e){ring[cursor++%ring.size()]=e;}
};
inline History history;
inline void record(const char* tag,U a=0,U b=0,U c=0,U d=0,U shader=0) {
    if(!on())return;
    std::lock_guard guard(history.lock);
    history.append(make(tag,a,b,c,d,shader));
}
inline bool visibleBefore(){return int32_t(until.load()-frame.load())>0;}
inline void alert(Kind k,U a=0,U b=0,U c=0,U d=0) {
    if(!on())return;
    // Первое событие каждого класса сохраняется, даже когда более слабый сигнал уже ожидает записи.
    if(k!=Manual && (seen.fetch_or(1u<<k)&(1u<<k)))return;
    std::lock_guard guard(history.lock);
    history.append(make(name(k),a,b,c,d));
    if(pending.load()==Quiet || red(k))pending.store(k);
    if(!visibleBefore() || !red(lamp.load()) || red(k))lamp.store(k);
    until.store(frame.load()+360);
}
inline bool visible() {
    return enabled && lamp.load(std::memory_order_relaxed)!=Quiet &&
           int32_t(until.load(std::memory_order_relaxed)-frame.load(std::memory_order_relaxed))>0;
}
inline void dwb(U a,U n,U before,bool installed) {
    if(!on())return;
    dwbHits.fetch_add(1,std::memory_order_relaxed);
    if((installed && before==observed) || (!installed && expectObserver.load()))alert(Dwb,a,n,before,observed);
}
inline void overflow(U a,U n,size_t queued) {
    if(queued>=(1u<<16u))alert(Overflow,a,n,queued);
}
inline void alias(U a,U copied,U expected,U latest) {
    record("ALIAS_COPY",a,0,copied,latest);
    if(copied!=expected || latest!=expected)alert(Alias,a,copied,expected,latest);
}
inline void direct(U a,U n,U data,bool overlap) {
    if(overlap)alert(Direct,a,n,data);
}
inline U end(U a,U n){return n>UINT64_MAX-a?UINT64_MAX:a+n;}
struct Slice {U address=0,size=0; Event writer{};};
// Этот индекс не использует m_dcc_bloom и не влияет на решение о пропуске.
// При вытеснении теряем только покрытие. Сравнение всегда по точному адресу и размеру.
struct Audit {
    std::array<Slice,128> slots{};
    std::mutex lock;
    std::atomic<U> pages[64]{};
    U replaced=0;
    static size_t key(U a){return ((a>>8)^(a>>16)^(a>>24))%128;}
    void mark(U a,U n) {
        if(!on()||!n||a==UINT64_MAX)return;
        std::lock_guard guard(lock);
        auto& e=slots[key(a)];
        if(e.size && e.address!=a)++replaced;
        e={a,n,{}};
        U lo=a>>16,hi=(end(a,n)-1)>>16;
        for(U p=lo;p<=hi && p-lo<4096;++p)pages[(p>>6)&63].fetch_or(U(1)<<(p&63),std::memory_order_release);
        record("CHECK",a,n,replaced);
    }
    void write(U a,U n) {
        if(!on()||!n||a==UINT64_MAX)return;
        U lo=a>>16,hi=(end(a,n)-1)>>16;
        if(hi-lo<32){
            U p=lo;
            for(;p<=hi;++p)if(pages[(p>>6)&63].load(std::memory_order_acquire)&(U(1)<<(p&63)))break;
            if(p>hi)return;
        }
        std::lock_guard guard(lock);
        for(auto& e:slots)if(e.size && !e.writer.tag && a<end(e.address,e.size) && e.address<end(a,n)){
            e.writer=make("WRITE",a,n,e.address,e.size);
            std::lock_guard h(history.lock);
            history.append(e.writer);
        }
    }
    void skip(U a,U n) {
        if(!on())return;
        std::lock_guard guard(lock);
        const auto& e=slots[key(a)];
        record("SKIP",a,n);
        if(e.address!=a||e.size!=n||!e.writer.tag)return;
        if(!(seen.load()&(1u<<Stale))){
            {std::lock_guard h(history.lock);auto w=e.writer;w.tag="PRIOR_WRITE";history.append(w);}
            alert(Stale,a,n,e.writer.address,e.writer.bytes);
        }
    }
    void reset() {
        std::lock_guard guard(lock);
        slots={}; replaced=0;
        for(auto& p:pages)p.store(0);
    }
};
inline Audit audit;
inline void depth(U a,U n,U count,U first) {if(count)alert(Depth,a,n,count,first);}
inline std::string fileBase(U q) {
    std::error_code ec;
    std::filesystem::create_directories("_Logs",ec);
    return "_Logs/Shadow-"+std::to_string(q);
}
inline void failed(const std::string& path){
    std::fprintf(stderr,"SW_SAVE_FAILED %s\n",path.c_str());
    lamp.store(Io);until.store(frame.load()+360);
}
inline bool save(const std::string& base,Kind k) {
    std::vector<Event> copy;
    copy.reserve(history.ring.size());
    U last=0;
    {
        std::lock_guard guard(history.lock);
        last=history.cursor;
        for(U i=last-std::min<U>(last,history.ring.size());i<last;++i)copy.push_back(history.ring[i%history.ring.size()]);
    }
    const auto path=base+".tsv";
    FILE* fp=std::fopen(path.c_str(),"wb");
    if(!fp){failed(path);return false;}
    std::fprintf(fp,"frame\tqpc\tevent\taddress_hex\tsize\tinfo_hex\taux_hex\tshader_hex\tserial\tsubmit\tpipeline_hex\n");
    for(auto& e:copy)std::fprintf(fp,"%u\t%llu\t%s\t%llx\t%llu\t%llx\t%llx\t%016llx\t%llu\t%llu\t%llx\n",
        e.f,(unsigned long long)e.time,e.tag,(unsigned long long)e.address,(unsigned long long)e.bytes,
        (unsigned long long)e.info,(unsigned long long)e.aux,(unsigned long long)e.shader,
        (unsigned long long)e.serial,(unsigned long long)e.submit,(unsigned long long)e.pipeline);
    bool ok=std::ferror(fp)==0;
    ok=std::fclose(fp)==0 && ok;
    if(!ok){failed(path);return false;}
    std::fprintf(stderr,"SW_SAVE reason=%s frame=%u rows=%zu total=%llu file=%s test=%d\n",name(k),frame.load(),
        copy.size(),(unsigned long long)last,path.c_str(),int(trial));
    return true;
}
}
