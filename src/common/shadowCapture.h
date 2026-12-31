// SPDX-License-Identifier: GPL-2.0-only
// Снимок активен от одного PrepareFrame до следующего. В фоне копий нет.
#pragma once
#include "common/shadowWatch.h"
#include "graphics/host_gpu/renderer/debugSample.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include <memory>
#include <thread>
namespace Libs::Graphics::ShadowProbe {
namespace sw=::ShadowWatch;
using U=sw::U;
struct Plane {
    std::string label;
    U address,size;
    uint32_t width,height;
    VkBuffer buffer{};
    VmaAllocation allocation{};
    const void* mapped{};
    std::vector<unsigned char> data;
};
struct Batch {
    std::string base;
    uint32_t frame;
    U bytes=0;
    unsigned cascades=0;
    std::vector<Plane> planes;
    Plane* find(const char* label) {
        for(auto& p:planes)if(p.label==label)return &p;
        return nullptr;
    }
};
inline std::unique_ptr<Batch> active;
inline std::atomic<bool> busy{};
struct Writer {
    std::thread worker;
    ~Writer(){if(worker.joinable())worker.join();}
};
inline Writer writer;
inline void writeBatch(std::unique_ptr<Batch> b) {
    auto path=b->base+"-gpu.txt";
    FILE* fp=std::fopen(path.c_str(),"wb");
    bool ok=fp!=nullptr;
    for(const auto& p:b->planes) {
        auto filename=b->base+"-"+p.label+".raw";
        FILE* file=std::fopen(filename.c_str(),"wb");
        bool wrote=false;
        if(file){
            wrote=p.data.size()==p.size && std::fwrite(p.data.data(),1,p.data.size(),file)==p.data.size();
            wrote=std::fclose(file)==0 && wrote;
        }
        ok=ok && wrote;
        if(fp)std::fprintf(fp,"%s addr=%llx width=%u height=%u size=%llu ok=%d\n",p.label.c_str(),
            (unsigned long long)p.address,p.width,p.height,(unsigned long long)p.size,int(wrote));
    }
    auto* a=b->find("R32");auto* d=b->find("D32");
    const bool exact=a && d;
    if(!exact){a=b->find("resolveZ");d=b->find("restoredZ");}
    const bool paired=a && d && a->width==d->width && a->height==d->height &&
        a->data.size()==a->size && d->data.size()==a->size;
    U count=0,first=0;
    if(paired){
        for(size_t off=0;off<a->size;off+=4)
            if(std::memcmp(a->data.data()+off,d->data.data()+off,4)!=0){
                if(!count)first=off/4;
                ++count;
            }
        sw::depth(a->address,a->size,count,first);
    }
    if(fp){
        std::fprintf(fp,"frame=%u exact=%d paired=%d diff=%llu first_pixel=%llu cascades=%u\n",b->frame,int(exact),int(paired),
            (unsigned long long)count,(unsigned long long)first,b->cascades);
        ok=(std::ferror(fp)==0)&&ok;
        ok=std::fclose(fp)==0 && ok;
    }
    if(!ok||b->planes.empty())sw::failed(path);
    std::fprintf(stderr,"SW_GPU frame=%u planes=%zu bytes=%llu paired=%d diff=%llu saved=%d file=%s\n",
        b->frame,b->planes.size(),(unsigned long long)b->bytes,int(paired),(unsigned long long)count,
        int(ok&&!b->planes.empty()),path.c_str());
    busy.store(false);
}
inline bool copy(GraphicContext& g,vk::CommandBuffer cmd,Image& image,const std::string& tag,bool stencil=false){
    if(!active || active->find(tag.c_str()) || image.backing.samples!=1 || image.backing.extent.depth!=1 ||
       image.backing.layers!=1 || !image.backing.subresource_states.empty())return false;
    const auto fmt=image.backing.format;
    if(stencil && fmt!=vk::Format::eD32SfloatS8Uint)return false;
    const bool depth=fmt==vk::Format::eD32SfloatS8Uint || fmt==vk::Format::eD32Sfloat;
    const auto state=image.backing.state;
    const uint32_t w=image.backing.extent.width,h=image.backing.extent.height;
    const U bpp=stencil?1u:depth?4u:image.info.bytes_per_block;
    const U n=U(w)*h*bpp;
    if(!n || w>4096 || h>2304 || bpp>16 || n+active->bytes>(96ull<<20) ||
       state.layout==vk::ImageLayout::eUndefined)return false;
    vk::BufferCreateInfo info{};
    info.size=n;
    info.usage=vk::BufferUsageFlagBits::eTransferDst;
    VmaAllocationCreateInfo alloc{};
    alloc.flags=VMA_ALLOCATION_CREATE_MAPPED_BIT|VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
    alloc.usage=VMA_MEMORY_USAGE_AUTO;
    VmaAllocationInfo result{};
    Plane p{};
    p.label=tag;p.width=w;p.height=h;p.address=image.info.data.address;p.size=n;
    if(vmaCreateBuffer(g.allocator,reinterpret_cast<const VkBufferCreateInfo*>(&info),&alloc,&p.buffer,&p.allocation,&result)!=VK_SUCCESS){
        std::fprintf(stderr,"SW_ALLOC_FAILED %s\n",tag.c_str());return false;
    }
    p.mapped=result.pMappedData;
    image.Transit(vk::ImageLayout::eTransferSrcOptimal,vk::AccessFlagBits2::eTransferRead,{},cmd);
    vk::BufferImageCopy region{};
    region.imageExtent=vk::Extent3D{w,h,1};
    region.imageSubresource={stencil?vk::ImageAspectFlagBits::eStencil:depth?vk::ImageAspectFlagBits::eDepth:vk::ImageAspectFlagBits::eColor,0,0,1};
    cmd.copyImageToBuffer(image.backing.image,vk::ImageLayout::eTransferSrcOptimal,vk::Buffer(p.buffer),1,&region);
    image.Transit(state.layout,state.access_mask,{},cmd);
    active->bytes+=n;
    active->planes.push_back(std::move(p));
    return true;
}
inline void pair(GraphicContext& g,CommandScheduler& s,Image& src,Image& dst) {
    if(!active || active->find("R32") || src.backing.format!=vk::Format::eR32Sfloat ||
       dst.backing.format!=vk::Format::eD32SfloatS8Uint || src.backing.extent!=dst.backing.extent ||
       src.backing.extent.width<960 || src.backing.extent.height<540 || src.backing.mip_levels!=1 ||
       dst.backing.mip_levels!=1 || src.info.data.address!=dst.info.data.address)return;
    s.EndRendering();
    auto cmd=s.Current().Handle();
    if(copy(g,cmd,src,"R32"))copy(g,cmd,dst,"D32");
}
inline void finish(GraphicContext& g,CommandScheduler& s){
    auto allocator=g.allocator;
    s.DeferOperation([allocator,b=std::move(active)]() mutable {
        for(auto& p:b->planes){
            if(p.mapped && vmaInvalidateAllocation(allocator,p.allocation,0,VK_WHOLE_SIZE)==VK_SUCCESS){
                auto* bytes=static_cast<const unsigned char*>(p.mapped);
                p.data.assign(bytes,bytes+p.size);
            }
            vmaDestroyBuffer(allocator,p.buffer,p.allocation);
        }
        if(writer.worker.joinable())writer.worker.join();
        writer.worker=std::thread(writeBatch,std::move(b));
    });
}
inline void tick(GraphicContext& g,CommandScheduler& s,uint32_t id,U flip){
    if(!sw::enabled)return;
    sw::frame.store(id,std::memory_order_relaxed);
    if(id==1 || id==1100)std::fprintf(stderr,"SW_READY frame=%u test=%d VRAM=%s\n",id,int(sw::trial),
        std::getenv("KYTY_DIAG_VRAM_ANOMALY")?std::getenv("KYTY_DIAG_VRAM_ANOMALY"):"unset");
    if(sw::trial){
        // Только лабораторный режим. Восемь чередующихся окон на одном процессе.
        static constexpr bool arms[]={false,true,true,false,true,false,false,true};
        if(id>=1200 && id<2640 && (id-1200)%180==0){
            auto i=(id-1200)/180;
            sw::audit.reset();
            sw::running.store(arms[i]);
            std::fprintf(stderr,"SW_BLOCK id=%u flip=%llu index=%u on=%d qpc=%llu\n",id,(unsigned long long)flip,i,
                int(arms[i]),(unsigned long long)sw::stamp());
        }
        if(id==2640){sw::running.store(true);std::fprintf(stderr,"SW_BENCH_DONE flip=%llu\n",(unsigned long long)flip);}
        static uint32_t inject=0;
        if(sw::manual.load() && !inject && id>=2640)inject=id+160;
        if(id==inject && inject){
            sw::record("TEST_ONLY");
            sw::dwb(0x51510000,64,sw::observed,true);
        }
    }
    if(!sw::on())return;
    sw::record("FRAME",flip,sw::dwbHits.exchange(0,std::memory_order_relaxed),s.CurrentTick());
    if(active)finish(g,s);
    if(busy.load())return;
    if(sw::manual.exchange(false))sw::alert(sw::Manual);
    const auto k=sw::pending.exchange(sw::Quiet);
    if(k==sw::Quiet)return;
    const auto base=sw::fileBase(sw::stamp());
    sw::record("TRIGGER",flip,sw::stamp(),Common::R3Diag::QpcFrequency(),uint64_t(k));
    if(!sw::save(base,k))return;
    if(k==sw::Depth)return;
    busy.store(true);
    active=std::make_unique<Batch>();
    active->frame=id;active->base=base;
}
}
