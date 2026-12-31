// SPDX-License-Identifier: GPL-2.0-only
// Только для диагностического стенда. Одна выборка в ячейке 160x90 для сравнения этапов.
#pragma once
#include "common/shadowCapture.h"
#include "graphics/host_gpu/renderer/cache/wgR8.h"
#include <array>
#include <unordered_set>
namespace Libs::Graphics::GateSeq {
using U=uint64_t;
constexpr unsigned NX=160, NY=90;
struct Tap {
    U addr,hash,serial,pipeline,offset;
    unsigned order,binding,w,h,format,bpp;
    char role;
};
struct Group {
    unsigned id=0,window=0,ix=0,dispatch=0,dropped=0;
    U start=0,finish=0,used=0,flip=0,ms=0;
    VkBuffer buffer{};
    VmaAllocation mem{};
    const unsigned char* cpu=nullptr;
    std::vector<Tap> taps;
    std::unordered_set<U> first;
};
inline std::unique_ptr<Group> active;
inline std::atomic<unsigned> inflight{};
inline unsigned WetMode(){
    static const unsigned mode=[]{
        const char* p=std::getenv("KYTY_WET_WATCH");
        return p && (p[0]=='1'||p[0]=='2') && !p[1]?unsigned(p[0]-'0'):0u;
    }();
    return mode;
}
inline U Capacity(const Group& a){
    return (a.window<1000000 && WetMode()?12ull:6ull)<<20;
}
inline U elapsed(){
    const auto t=GameplayStartNs().load(std::memory_order_acquire);
    if(!t)return 0;
    return U((std::chrono::steady_clock::now().time_since_epoch().count()-t)/1000000);
}
inline bool allocate(GraphicContext& g,Group& a){
    vk::BufferCreateInfo info{};
    info.size=Capacity(a);
    info.usage=vk::BufferUsageFlagBits::eTransferDst;
    VmaAllocationCreateInfo alloc{};
    alloc.flags=VMA_ALLOCATION_CREATE_MAPPED_BIT|VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
    alloc.usage=VMA_MEMORY_USAGE_AUTO;
    VmaAllocationInfo result{};
    if(vmaCreateBuffer(g.allocator,reinterpret_cast<const VkBufferCreateInfo*>(&info),&alloc,&a.buffer,&a.mem,&result)!=VK_SUCCESS)return false;
    a.cpu=static_cast<const unsigned char*>(result.pMappedData);
    if(a.cpu)return true;
    vmaDestroyBuffer(g.allocator,a.buffer,a.mem);
    return false;
}
inline void read(vk::CommandBuffer cmd,Image& image,U hash,unsigned binding,char role) {
    auto& a=*active;
    const auto& b=image.backing;
    const unsigned w=b.extent.width,h=b.extent.height;
    const bool probe=(role=='D' || role=='X') && WetMode()==2;
    if(probe && (w<160 || w>4096 || h<90 || h>4096 || w%4))return;
    if(!(probe || (w==1920 && h==1080)||(w==960 && h==540)||(w==480 && h==270)||
         (role=='F' && ((w==3840 && h==2160)||(w==2560 && h==1440)))))return;
    if(b.samples!=1 || b.layers!=1 || b.extent.depth!=1 || image.info.IsBlock() ||
       !b.subresource_states.empty() || b.state.layout==vk::ImageLayout::eUndefined)return;
    const auto fmt=b.format;
    const bool d16=probe && fmt==vk::Format::eD16Unorm;
    const bool depth=d16 || fmt==vk::Format::eD32SfloatS8Uint || fmt==vk::Format::eD32Sfloat;
    if(!depth && image.info.IsDepth())return;
    const unsigned bpp=d16?2:depth?4:image.info.bytes_per_block;
    if(!bpp || bpp>16 || bpp%3==0)return;
    const U addr=image.info.data.address;
    const U key=addr^(U(static_cast<unsigned>(fmt))<<44);
    if(role=='R' && !a.first.insert(key).second)return;
    const U size=U(w)*bpp*NY;
    // Оставляем место для входа апскейлера и вывода даже при избытке временных ресурсов.
    const U capacity=Capacity(a);
    const U limit=(role=='F'||role=='P')?capacity:capacity-(2ull<<20);
    if(a.used+size>limit){a.dropped++;return;}
    std::array<vk::BufferImageCopy,NY> rows{};
    for(unsigned y=0;y<NY;y++){
        auto& r=rows[y];
        r.bufferOffset=a.used+U(y)*w*bpp;
        r.imageSubresource={depth?vk::ImageAspectFlagBits::eDepth:vk::ImageAspectFlagBits::eColor,0,0,1};
        r.imageOffset=vk::Offset3D{0,int((2*y+1)*h/(2*NY)),0};
        r.imageExtent=vk::Extent3D{w,1,1};
    }
    const auto state=b.state;
    const auto info=Common::VramAnomaly::CurrentCommand();
    image.Transit(vk::ImageLayout::eTransferSrcOptimal,vk::AccessFlagBits2::eTransferRead,{},cmd);
    cmd.copyImageToBuffer(b.image,vk::ImageLayout::eTransferSrcOptimal,vk::Buffer(a.buffer),NY,rows.data());
    image.Transit(state.layout,state.access_mask,{},cmd);
    a.taps.push_back({addr,hash,info.serial,info.pipeline,a.used,a.dispatch,binding,w,h,static_cast<unsigned>(fmt),bpp,role});
    a.used+=size;
}
inline void dump(VmaAllocator allocator,std::unique_ptr<Group> a){
    auto base=std::string("capture/seq-")+std::to_string(a->window)+"-"+std::to_string(a->ix);
    bool ok=a->used && vmaInvalidateAllocation(allocator,a->mem,0,VK_WHOLE_SIZE)==VK_SUCCESS;
    FILE* csv=std::fopen((base+".csv").c_str(),"wb");
    FILE* bin=std::fopen((base+".bin").c_str(),"wb");
    ok=ok && csv && bin;
    U offset=0;
    if(ok){
        std::fprintf(csv,"window,ix,id,flip,ms,qpc0,qpc1,order,role,hash,binding,addr,serial,pipeline,w,h,fmt,bpp,offset\n");
        std::vector<unsigned char> packed(NX*NY*16);
        for(const auto& p:a->taps){
            for(unsigned y=0;y<NY;y++){
                const auto* row=a->cpu+p.offset+y*p.w*p.bpp;
                for(unsigned x=0;x<NX;x++)std::memcpy(packed.data()+(y*NX+x)*p.bpp,row+((2*x+1)*p.w/(2*NX))*p.bpp,p.bpp);
            }
            const auto bytes=NX*NY*p.bpp;
            if(std::fwrite(packed.data(),1,bytes,bin)!=bytes)ok=false;
            std::fprintf(csv,"%u,%u,%u,%llu,%llu,%llu,%llu,%u,%c,%016llx,%u,%llx,%llu,%llx,%u,%u,%u,%u,%llu\n",
               a->window,a->ix,a->id,(unsigned long long)a->flip,(unsigned long long)a->ms,
               (unsigned long long)a->start,(unsigned long long)a->finish,p.order,p.role,(unsigned long long)p.hash,p.binding,
               (unsigned long long)p.addr,(unsigned long long)p.serial,(unsigned long long)p.pipeline,
               p.w,p.h,p.format,p.bpp,(unsigned long long)offset);
            offset+=bytes;
        }
    }
    if(csv){if(std::ferror(csv))ok=false;if(std::fclose(csv))ok=false;}
    if(bin){if(std::ferror(bin))ok=false;if(std::fclose(bin))ok=false;}
    vmaDestroyBuffer(allocator,a->buffer,a->mem);
    std::fprintf(stderr,"GSEQ window=%u ix=%u id=%u flip=%llu ms=%llu taps=%zu lost=%u ok=%d\n",a->window,a->ix,
        a->id,(unsigned long long)a->flip,(unsigned long long)a->ms,a->taps.size(),a->dropped,int(ok));
    inflight.fetch_sub(1);
}
// Приоритет F9. Периодические пробы и срабатывания хранятся отдельно.
inline bool begin(GraphicContext& g,unsigned w,unsigned ix,U ms){
    auto b=std::make_unique<Group>();
    b->window=w;b->ix=ix;b->ms=ms;b->start=ShadowWatch::stamp();
    if(inflight.load()>=5 || !allocate(g,*b)){
        std::fprintf(stderr,"GSEQ_LIMIT window=%u ix=%u\n",w,ix);return false;
    }
    inflight.fetch_add(1);
    active=std::move(b);
    return true;
}
inline void sample(GraphicContext& g,unsigned frame){
    static const bool enabled=ShadowWatch::flag("KYTY_GATE_SEQ");
    if(!enabled || active)return;
    const U ms=elapsed();
    if(!ms)return;
    static U next=1000,trigger=0;
    static unsigned periodic=1000000,hit=2000000;
    // После разделения старый сигнал HDR может исчезнуть. Не теряем запрос во время F9.
    const bool r8 = WgR8::pending.load(std::memory_order_relaxed);
    const bool alarm=(r8 || ShadowWatch::hdr_hit.load(std::memory_order_relaxed)==frame) && ms>=trigger;
    if(!alarm && ms<next)return;
    if(begin(g,alarm?hit++:periodic++,0,ms)){
        if(alarm)trigger=ms+2000;
        if(alarm && r8){
            WgR8::pending.store(false,std::memory_order_relaxed);
            std::fprintf(stderr,"WG_R8_PROBE frame=%u window=%u\n",frame,active->window);
        }
        next=ms+10000;
        std::fprintf(stderr,"HDR_PROBE frame=%u ms=%llu hit=%d window=%u\n",frame,(unsigned long long)ms,int(alarm),active->window);
    }
}
inline void tick(GraphicContext& g,CommandScheduler& s,vk::CommandBuffer cmd,Image& image,unsigned id,U flip){
    static const bool enabled=ShadowWatch::flag("KYTY_GATE_SEQ");
    if(!enabled)return;
    if(active){
        ++active->dispatch;
        if(active->window<1000000)read(cmd,image,0,0,'F');
        active->id=id;
        active->flip=flip;
        active->finish=ShadowWatch::stamp();
        s.DeferOperation([allocator=g.allocator,b=std::move(active)]() mutable {dump(allocator,std::move(b));});
    }
    const U ms=elapsed();
    static unsigned window=0,index=0;
    if(!ms || (!index && !ShadowProbe::active))return;
    if(!index)std::fprintf(stderr,"GSEQ_ARM window=%u ms=%llu flip=%llu qpc=%llu\n",window,
        (unsigned long long)ms,(unsigned long long)flip,(unsigned long long)ShadowWatch::stamp());
    if(begin(g,window,index,ms) && ++index==16){index=0;++window;}
}
}
