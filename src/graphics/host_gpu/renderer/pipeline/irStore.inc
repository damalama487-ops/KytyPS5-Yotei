namespace GraphImage {
using namespace ShaderRecompiler;
using namespace ShaderRecompiler::IR;
using Words=std::vector<uint32_t>;
struct Blob {
    std::vector<unsigned char> data;
    uint64_t checksum{};
    size_t count{};
    size_t bytes() const {return data.capacity()+sizeof(*this);}
};
struct Input {
    std::span<const uint32_t> s;
    bool ok=true;
    uint32_t get(){if(s.empty()){ok=false;return 0;} auto v=s.front(); s=s.subspan(1);return v;}
    std::span<const uint32_t> take(){auto n=get();if(n>s.size()){ok=false;return {};}auto w=s.first(n);s=s.subspan(n);return w;}
};
template<class F> void refs(ResourcePlan& p,F op){
    for(auto& d:p.descriptor_sources) {
        for(auto& x:d.dwords) op(x);
        if(auto& i=d.indirect_descriptor;i){op(i->key_count);op(i->selector_first);op(i->selector_mask);}
    }
    for(auto& r:p.srt_reads) op(r.value);
}
bool pack(Program& p,Blob& blob) {
    if(p.shader_info_complete || !p.resource_tracking_complete ||
       !p.control_flow.empty() || !p.control_phi_predecessors.empty() || p.srt_tape ||
       !p.scalar_writes.empty() || !p.source_reads.empty() || p.uniform_fill.fill.words || p.export_info.size()>65536 ||
       !(p.bindings==Bindings{}) || p.exact_per_vertex_mask || p.user_data_base!=(p.stage==ShaderType::Vertex?8u:0u)) return false;
    Writer w;
    bool complete=true;
    auto id=[&](const auto& map,auto* ref)->uint32_t{
        auto it=map.find(ref);
        if(it!=map.end())return it->second;
        complete=false;
        return 0;
    };
    ResourcePlan shell;
    shell.stage=p.stage; shell.shader_hash=p.shader_hash; shell.user_data_base=p.user_data_base;
    shell.user_data_count=p.user_data_count; shell.memory_info=p.memory_info;
    shell.descriptor_sources=p.descriptor_sources; shell.info=p.info;
    shell.srt_reads=p.srt_reads; shell.selector_groups=p.selector_groups;
    shell.resource_tracking_complete=p.resource_tracking_complete;
    shell.srt_plan_complete=p.srt_plan_complete;
    shell.requires_specialization_memory=p.requires_specialization_memory;
    shell.capture_specialization_reads=p.capture_specialization_reads;
    refs(shell,[](Value& v){v=Value{};});
    Words sk;
    if(!SerializePlan(shell,sk))return false;
    w.Words(sk);
    w.U32(p.export_info.size());
    for(const auto& e:p.export_info){
        w.U32(static_cast<uint32_t>(e.kind));w.U32(e.target);w.U32(e.index);w.U32(e.en);
        w.U32(e.done);w.U32(e.compr);w.U32(e.vm);
    }
    w.U32(p.wave_size);w.U32(p.scratch_dwords);w.U32(p.dispatcher_fallback);
    w.U32(p.pair_by_rule);w.U32(p.has_address_writes);w.U32(static_cast<uint32_t>(p.cfg_failure_kind));
    std::unordered_map<const Block*,uint32_t> blocks{{nullptr,0}};
    std::unordered_map<const Inst*,uint32_t> ids;
    std::vector<const Inst*> order;
    auto register_inst=[&](const Inst& i){
        ids.emplace(&i,order.size()); order.push_back(&i);
        w.U32(static_cast<uint32_t>(i.GetOpcode()));w.U64(i.Flags<uint64_t>());
    };
    w.U32(p.blocks.size());
    for(auto* b:p.blocks){
        blocks.emplace(b,blocks.size());
        w.U32(b->Instructions().size());
        for(const auto& i:*b)register_inst(i);
    }
    w.U32(p.value_storage.size());
    for(const auto& i:p.value_storage)register_inst(i);
    auto value=[&](Value v){
        if(auto* i=v.TryInstruction()) w.U32(id(ids,i));
        else {if(v.RawType()==Type::Opaque)complete=false;w.U32(0x80000000u|static_cast<uint32_t>(v.RawType())); w.U64(v.ImmediateBits());}
    };
    for(auto* i:order){
        w.U32(i->NumArgs());
        for(size_t j=0;j<i->NumArgs();++j){
            if(i->GetOpcode()==ValueOpcode::Phi)w.U32(id(blocks,i->PhiBlock(j)));
            value(i->Arg(j));
        }
    }
    for(auto* i:order){
        w.U32(i->Uses().size());
        for(auto u:i->Uses()){w.U32(id(ids,u.user));w.U32(u.operand);}
    }
    for(auto* b:p.blocks){
        const auto& t=b->terminator;
        w.U32(b->id);w.U32(b->start_pc);w.U32(b->end_pc);w.U32(b->IsSsaSealed());
        value(b->condition);value(b->indirect_target);
        w.U32(static_cast<uint32_t>(t.kind)); w.U32(t.indexed);w.U32(t.loop_header);
        for(auto* dest:{t.true_block,t.false_block,t.merge_block,t.continue_block})w.U32(id(blocks,dest));
        w.U32(t.cases.size());
        for(auto& c:t.cases){w.U32(c.value);w.U32(id(blocks,c.target));}
        w.U32(b->ImmSuccessors().size());
        for(auto* s:b->ImmSuccessors())w.U32(id(blocks,s));
    }
    refs(p,value);
    if(!complete || p.blocks.empty() || p.blocks.size()>65536 || order.size()>1000000)return false;
    blob.count=w.words.size();
    if(blob.count>16*1024*1024)return false;
    auto size=blob.count*4;
    std::vector<unsigned char> scratch(ZSTD_compressBound(size));
    auto n=ZSTD_compress(scratch.data(),scratch.size(),w.words.data(),size,1);
    if(ZSTD_isError(n))return false;
    blob.data.assign(scratch.begin(),scratch.begin()+n);
    blob.checksum=XXH3_64bits(blob.data.data(),n);
    return true;
}
// Только для собственного локального кэша. Внешняя запись уже проверена до распаковки.
bool unpack(const Blob& blob,const PrecompileReuseIdentity& identity,TranslateResult& result){
    if(!blob.count || blob.count>16*1024*1024 ||
       XXH3_64bits(blob.data.data(),blob.data.size())!=blob.checksum)return false;
    Words raw(blob.count);
    if(ZSTD_decompress(raw.data(),raw.size()*4,blob.data.data(),blob.data.size())!=raw.size()*4)return false;
    Input in{raw};
    auto& p=result.program;
    if(!DeserializePlan(in.take(),p) || p.shader_hash!=identity.shader_hash ||
       p.stage!=identity.stage || p.user_data_base!=(p.stage==ShaderType::Vertex?8u:0u) || p.user_data_count!=identity.user_data_count)return false;
    const auto exports=in.get();
    if(exports>65536 || exports>in.s.size()/7)return false;
    for(uint32_t n=0;n<exports;n++){
        auto& e=p.export_info.emplace_back();
        e.kind=static_cast<decltype(e.kind)>(in.get());e.target=in.get();e.index=in.get();e.en=in.get();
        e.done=in.get();e.compr=in.get();e.vm=in.get();
    }
    p.wave_size=in.get();p.scratch_dwords=in.get();p.dispatcher_fallback=in.get();
    p.pair_by_rule=in.get();p.has_address_writes=in.get();p.cfg_failure_kind=static_cast<decltype(p.cfg_failure_kind)>(in.get());
    std::vector<Inst*> order;
    std::vector<Block*> blocks{nullptr};
    auto append=[&](std::list<Inst>& code,Block* b){
        auto n=in.get();
        if(n>in.s.size()/3 || n+order.size()>1000000){in.ok=false;return;}
        for(;n && in.ok;--n){
            auto raw_op=in.get();
            if(raw_op>=static_cast<uint32_t>(ValueOpcode::Count)){in.ok=false;return;}
            auto op=static_cast<ValueOpcode>(raw_op);
            auto lo=in.get();auto hi=in.get();
            auto& i=code.emplace_back(op,lo|(uint64_t(hi)<<32));
            if(b)i.SetParent(b);
            order.push_back(&i);
        }
    };
    const auto blockCount=in.get();
    if(!blockCount || blockCount>65536 || blockCount>in.s.size())return false;
    for(auto n=blockCount;n && in.ok;--n){
        auto* b=p.block_storage.emplace_back(std::make_unique<Block>()).get();
        p.blocks.push_back(b);blocks.push_back(b);append(b->Instructions(),b);
    }
    append(p.value_storage,nullptr);
    if(!in.ok)return false;
    auto value=[&](){
        auto x=in.get();
        if(!(x&0x80000000u)){
            if(x>=order.size()){in.ok=false;return Value{};}
            return Value(order[x]);
        }
        auto lo=in.get();auto hi=in.get();
        auto type=x&0x7fffffffu;
        if(type==static_cast<uint32_t>(Type::Opaque) || type>static_cast<uint32_t>(Type::Bvh8Result) ||
           (type && !std::has_single_bit(type))){in.ok=false;return Value{};}
        return Value::FromImmediateBits(static_cast<Type>(type),lo|(uint64_t(hi)<<32));
    };
    auto block=[&](){auto x=in.get();if(x>=blocks.size()){in.ok=false;return blocks[0];}return blocks[x];};
    for(auto* i:order){
        auto n=in.get();
        if(i->GetOpcode()==ValueOpcode::Phi){
            if(n>in.s.size()/2)return false;
            while(n--){auto* b=block();auto v=value();if(!in.ok || !b)return false;i->AddPhiOperand(b,v);}
        }else{
            if(n!=i->NumArgs())return false;
            for(size_t j=0;j<n;++j)i->SetArg(j,value());
        }
    }
    for(auto* i:order){
        if(in.get()!=i->UseCount())return false;
        for(auto& u:i->MutableUses()){
            const auto index=in.get();if(index>=order.size())return false;
            u.user=order[index];u.operand=in.get();
            if(u.operand>=u.user->NumArgs() || u.user->Arg(u.operand).TryInstruction()!=i)return false;
        }
    }
    for(auto* b:p.blocks){
        auto& t=b->terminator;
        b->id=in.get();b->start_pc=in.get();b->end_pc=in.get();if(in.get())b->SsaSeal();
        b->condition=value();b->indirect_target=value();
        t.kind=static_cast<decltype(t.kind)>(in.get());t.indexed=in.get();t.loop_header=in.get();
        for(auto** dest:{&t.true_block,&t.false_block,&t.merge_block,&t.continue_block})*dest=block();
        for(auto n=in.get();n && in.ok;--n){auto x=in.get();t.cases.push_back({x,block()});}
        for(auto n=in.get();n;--n){auto* next=block();if(!next)return false;b->AddBranch(next);}
    }
    refs(p,[&](Value& x){x=value();});
    return in.ok && in.s.empty();
}
}

// Включается внутри Libs::Graphics. Файлы только для локального доверенного кэша.
// Одна запись на программу до специализации. Вызовы с гостевым кодом исключает CompileModule.
class IrStore {
    using Blob=GraphImage::Blob;
    using Id=PrecompileReuseIdentity;
    using Result=ShaderRecompiler::TranslateResult;
    using Record=PrecompileStageRecord;
    using Path=std::filesystem::path;
    using Ptr=std::shared_ptr<const Blob>;
    struct Slot {
        const Record* source{};
        uint64_t key{};
        std::atomic_flag writer=ATOMIC_FLAG_INIT;
        bool global=false;
        std::atomic_flag seeding=ATOMIC_FLAG_INIT;
        // В режиме полной загрузки снимок после публикации не заменяется.
        std::atomic<bool> ready{false};
        Ptr resident;
    };
    struct Pool {
        size_t used=0;
        std::deque<Slot*> fifo;
    };
    std::unordered_map<uint64_t,Slot> slots;
    std::unordered_map<std::string,std::vector<Slot*>> packages;
    Path dir;
    uint64_t profile;
    size_t limit;
    bool fillMissing;
    const bool all,packed;
    std::atomic<uint64_t> packAttempts{},packRead{},packInvalid{};
    Pool pools[2];
    std::mutex ram,queue;
    std::condition_variable cv;
    std::deque<const std::vector<Slot*>*> jobs;
    std::atomic<bool> stop{false};
    std::thread loader;
    std::atomic<uint64_t> saved{},worker{},live{},prefetched{},rejected{},evicted{},misses{};
    Slot* find(const Id& id){
        auto it=slots.find(ProgramKey(id));
        if(it==slots.end() || !SameProgram(*it->second.source,id))return nullptr;
        return &it->second;
    }
    static auto identity(const Record& r){
        Writer w;
        w.U32(static_cast<uint32_t>(r.stage));w.U64(r.shader_hash);
        w.U32(r.user_data.size());w.U32(RecordIdentity(r).lds_storage);
        w.Words(r.static_key);w.Words(r.code);
        return std::move(w.words);
    }
    Path path(const Slot& s)const{return dir/(HexKey(s.key)+".ir");}
    static constexpr uint64_t version=0x315249544b000001ull;
    static constexpr size_t maxBytes=32u<<20;
    using Header=std::array<uint64_t,7>;
    Ptr read(const Slot& s) {
        std::ifstream f(path(s),std::ios::binary|std::ios::ate);
        if(!f)return {};
        auto bytes=f.tellg();
        f.seekg(0);
        return readEntry(f,s,static_cast<std::streamoff>(bytes));
    }
    Ptr readEntry(std::istream& f,const Slot& s,std::streamoff bytes) {
        const auto key=identity(*s.source);
        auto tag=key;
        Header h{};
        if(!f.read(reinterpret_cast<char*>(h.data()),sizeof(h)) ||
           h[0]!=version || h[1]!=profile || h[2]!=s.key || !h[3] || h[3]>16u*1024*1024 ||
           !h[4] || h[4]>maxBytes || bytes!=std::streamoff(sizeof(h)+key.size()*4+h[4]) ||
           h[6]!=XXH3_64bits(h.data(),sizeof(h)-8) ||
           !f.read(reinterpret_cast<char*>(tag.data()),tag.size()*4) || key!=tag)return {};
        auto b=std::make_shared<Blob>();
        b->count=h[3];b->data.resize(h[4]);b->checksum=h[5];
        if(!f.read(reinterpret_cast<char*>(b->data.data()),h[4]) ||
           XXH3_64bits(b->data.data(),h[4])!=b->checksum ||
           ZSTD_getFrameContentSize(b->data.data(),h[4])!=b->count*4)return {};
        return b;
    }
    bool write(const Slot& s,const Blob& b){
        if(b.data.empty() || b.data.size()>maxBytes)return false;
        Header h={version,profile,s.key,b.count,b.data.size(),b.checksum,0};
        h[6]=XXH3_64bits(h.data(),sizeof(h)-8);
        const auto key=identity(*s.source);
        const auto dest=path(s);
        auto tmp=dest;
        tmp+="."+HexKey(static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()))+".tmp";
        std::ofstream f(tmp,std::ios::binary|std::ios::trunc);
        if(!f)return false;
        f.write(reinterpret_cast<const char*>(h.data()),sizeof(h));
        f.write(reinterpret_cast<const char*>(key.data()),key.size()*4);
        f.write(reinterpret_cast<const char*>(b.data.data()),b.data.size());
        f.close();
        std::error_code ec;
        if(f){std::filesystem::rename(tmp,dest,ec);if(!ec)return true;}
        std::filesystem::remove(tmp,ec);
        return false;
    }
    void retain(Slot& s,Ptr b){
        if(!b || b->bytes()>limit)return;
        std::lock_guard lock(ram);
        if(s.resident)return;
        auto& p=pools[s.global];
        if(s.global && p.used+b->bytes()>limit)return;
        while(p.used+b->bytes()>limit){
            auto* old=p.fifo.front();p.fifo.pop_front();
            p.used-=old->resident->bytes();old->resident.reset();++evicted;
        }
        p.used+=b->bytes();
        if(!all)p.fifo.push_back(&s);
        s.resident=std::move(b);
        if(all)s.ready.store(true,std::memory_order_release);
    }
    // KYIRPK01: заголовок из пяти 64-битных слов, затем отсортированные
    // пары (ключ, длина) и исходные записи IR подряд. Только локальный кэш.
    void loadPack(){
        using Pair=std::array<uint64_t,2>;
        ++packAttempts;
        std::ifstream f(dir/"programs.irpack",std::ios::binary|std::ios::ate);
        if(!f)return;
        const auto bytes=static_cast<std::streamoff>(f.tellg());
        f.seekg(0);
        std::array<uint64_t,5> h{};
        if(!f.read(reinterpret_cast<char*>(h.data()),sizeof(h)) ||
           std::memcmp(h.data(),"KYIRPK01",8)!=0 || h[1]!=profile ||
           h[2]==0 || h[2]>1000000 || bytes<0)return;
        const uint64_t start=sizeof(h)+h[2]*sizeof(Pair);
        if(start>uint64_t(bytes) || h[3]!=uint64_t(bytes)-start)return;
        std::vector<Pair> index(static_cast<size_t>(h[2]));
        if(!f.read(reinterpret_cast<char*>(index.data()),index.size()*sizeof(Pair)))return;
        uint64_t check=14695981039346656037ull;
        auto mix=[&](const void* data,size_t n){
            auto* p=static_cast<const unsigned char*>(data);
            for(size_t i=0;i<n;++i)check=(check^p[i])*1099511628211ull;
        };
        mix(h.data(),32);
        mix(index.data(),index.size()*sizeof(Pair));
        if(check!=h[4])return;
        uint64_t left=h[3],previous=0;
        bool first=true;
        for(const auto& [key,len]:index){
            if(len<=sizeof(Header) || len>(64u<<20) || len>left || (!first && key<=previous))return;
            first=false;
            previous=key;
            left-=len;
        }
        if(left)return;
        uint64_t next=start;
        for(const auto& [key,len]:index){
            if(stop)return;
            next+=len;
            const auto it=slots.find(key);
            if(it!=slots.end() && !it->second.ready.load(std::memory_order_acquire)){
                auto& slot=it->second;
                if(auto b=readEntry(f,slot,static_cast<std::streamoff>(len))){
                    retain(slot,b);
                    ++packRead;
                    continue;
                }
                ++packInvalid;
            }
            // При пропуске или ошибке следующая запись начинается в известной позиции.
            f.clear();
            f.seekg(static_cast<std::streamoff>(next));
            if(!f)return;
        }
    }
    // Один фоновый поток. При неполном наборе файлов готовые снимки уже доступны,
    // оставшиеся запросы обрабатываются штатно. Не используем имена пакетов.
    void loadAll(){
        const auto start=std::chrono::steady_clock::now();
        if(packed)loadPack();
        // Неполное или недоступное хранилище дополняется только отсутствующими записями.
        size_t absent=0;
        for(auto& [key,s]:slots){
            if(stop)return;
            if(s.ready.load(std::memory_order_acquire))continue;
            if(auto b=read(s)){retain(s,b);++prefetched;}
            else ++absent;
        }
        const auto ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
        std::lock_guard lock(ram);
        size_t resident=0;
        for(auto& [key,s]:slots)resident+=s.ready.load(std::memory_order_relaxed);
        if(packed)std::fprintf(stderr,"IR_PACK opens=%llu valid=%llu invalid=%llu loose=%llu\n",
            (unsigned long long)packAttempts.load(),(unsigned long long)packRead.load(),
            (unsigned long long)packInvalid.load(),(unsigned long long)prefetched.load());
        std::fprintf(stderr,"IR_ALL eligible=%zu resident=%zu missing_or_invalid=%zu bytes=%zu cap=%zu ms=%.3f\n",
                     slots.size(),resident,absent,pools[1].used,limit,ms);
    }
    void load(){
        for(;;){
            std::unique_lock lock(queue);
            cv.wait(lock,[this]{return stop.load() || !jobs.empty();});
            if(stop)return;
            auto* job=jobs.front();jobs.pop_front();
            lock.unlock();
            for(auto* s:*job){
                if(stop)return;
                {
                    std::lock_guard hold(ram);
                    if(s->resident)continue;
                    // Общий пакет отсортирован от крупных программ. Не читаем тысячи
                    // файлов ради последних 64 КиБ. У локальных пакетов свой резерв.
                    if(s->global && limit-pools[1].used<=(64u<<10))continue;
                }
                if(auto b=read(*s)){retain(*s,b);++prefetched;}
            }
        }
    }
public:
    // Только после завершения всех потоков --precompile-only. Не меняем .reuse
    // и исходные снимки. Старый пакет остаётся доступен до публикации нового.
    void finishPack(const std::atomic<bool>& cancel) {
        if (!fillMissing || slots.empty() || cancel.load()) return;
        const auto dest=dir/"programs.irpack";
        std::error_code ec;
        if (!saved.load() && std::filesystem::is_regular_file(dest,ec)) return;
        auto tmp=dest;
        tmp+="."+HexKey(static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()))+".tmp";
        using Pair=std::array<uint64_t,2>;
        std::vector<Pair> index;
        for (const auto& [key,slot]:slots) {
            if (cancel.load()) return;
            const auto path_ir=path(slot);
            if (!std::filesystem::exists(path_ir,ec)) {
                if (ec) return;
                continue;
            }
            const auto len=std::filesystem::file_size(path_ir,ec);
            if (ec || len<=sizeof(Header) || len>(64u<<20)) return;
            index.push_back({key,len});
        }
        if (index.empty() || index.size()>1000000) return;
        std::sort(index.begin(),index.end());
        std::array<uint64_t,5> header={0,profile,index.size(),0,14695981039346656037ull};
        std::memcpy(header.data(),"KYIRPK01",8);
        for (const auto& item:index) header[3]+=item[1];
        auto mix=[&](const void* data,size_t n) {
            const auto* bytes=static_cast<const unsigned char*>(data);
            for (size_t i=0;i<n;++i) header[4]=(header[4]^bytes[i])*1099511628211ull;
        };
        mix(header.data(),32);
        mix(index.data(),index.size()*sizeof(Pair));
        std::ofstream f(tmp,std::ios::binary|std::ios::trunc);
        if (!f) return;
        auto emit=[&](const void* ptr,size_t n) { f.write(reinterpret_cast<const char*>(ptr),n); };
        emit(header.data(),sizeof(header));
        emit(index.data(),index.size()*sizeof(Pair));
        size_t written=0;
        for (const auto& [key,len]:index) {
            if (cancel.load() || !f) break;
            const auto& slot=slots.at(key);
            const auto blob=read(slot);
            if (!blob) break;
            const auto tag=identity(*slot.source);
            if (sizeof(Header)+tag.size()*4+blob->data.size()!=len) break;
            Header h={version,profile,key,blob->count,blob->data.size(),blob->checksum,0};
            h[6]=XXH3_64bits(h.data(),sizeof(h)-8);
            emit(h.data(),sizeof(h));
            emit(tag.data(),tag.size()*4);
            emit(blob->data.data(),blob->data.size());
            ++written;
        }
        f.close();
        if (f && written==index.size() && !cancel.load()) {
            std::filesystem::rename(tmp,dest,ec);
            if (!ec) {
                std::fprintf(stderr,"IR_PACK_BUILT count=%zu bytes=%llu\n",written,
                    (unsigned long long)(sizeof(header)+index.size()*sizeof(Pair)+header[3]));
                return;
            }
        }
        std::filesystem::remove(tmp,ec);
        std::fprintf(stderr,"IR_PACK_BUILD_SKIPPED count=%zu\n",written);
    }
    static constexpr size_t AllBytes=384u<<20;
    using Records=std::unordered_map<uint64_t,std::vector<const Record*>>;
    IrStore(const Records& records,Path root,uint64_t id,size_t cap=64u<<20,bool seed=false,bool preloadAll=false,bool usePack=false)
        :dir(std::move(root)),profile(id),limit(cap),fillMissing(seed),all(preloadAll),packed(usePack && preloadAll){
        std::error_code ec;
        std::filesystem::create_directories(dir,ec);
        if(ec)return;
        std::unordered_map<uint64_t,std::vector<Slot*>> routes;
        for(auto& [key,items]:records){
            for(auto* r:items){
                if(!r->revision || r->table_mode || !r->back_code.empty() || r->code.empty() ||
                   (r->stage!=ShaderType::Compute && r->stage!=ShaderType::Vertex && r->stage!=ShaderType::Pixel))continue;
                auto& s=slots[key];s.source=r;s.key=key;
                if(all){s.global=true;break;}
                if(r->code.size()>=12){
                    auto* t=r->code.data()+r->code.size()-12;
                    if(!std::memcmp(t,"barefoot",8))routes[(uint64_t(t[2])<<32)|t[8]].push_back(&s);
                }
                break;
            }
        }
        if(all){
            if(limit && !slots.empty())loader=std::thread([this]{loadAll();});
            return;
        }
        auto map=dir.parent_path()/"ir.packages";
        if(!limit || std::filesystem::file_size(map,ec)>(8u<<20) || ec)return;
        std::ifstream f(map);
        std::string name;
        if(!(f>>name) || name!="XPPS_IR_V1")return;
        uint64_t footer;
        size_t total=0;
        while(f>>std::hex>>footer>>name){
            if(name.size()>256 || ++total>500000)return;
            auto it=routes.find(footer);
            if(it==routes.end())continue;
            for(auto* s:it->second){
                if(++total>500000)return;
                packages[name].push_back(s);
                if(name=="*")s->global=true;
            }
        }
        if(!f.eof() || packages.empty())return;
        // Общие программы с большим объёмом кода получают место первыми.
        if(auto it=packages.find("*");it!=packages.end())
            std::stable_sort(it->second.begin(),it->second.end(),[](auto* a,auto* b){
                return a->source->code.size()>b->source->code.size();
            });
        loader=std::thread([this]{load();});
        enqueue("*");
    }
    void enqueue(std::string_view name){
        if(all || !loader.joinable())return;
        auto it=packages.find(std::string(name));
        if(it==packages.end())return;
        {std::lock_guard lock(queue);if(jobs.size()>=128)return;jobs.push_back(&it->second);}
        cv.notify_one();
    }
    // Только по явному запросу во время --precompile-only. Не трогаем .reuse.
    bool needsSeed(const Record& r){
        if(!fillMissing || !r.revision || r.table_mode)return false;
        auto* s=find(RecordIdentity(r));
        if(!s || s->seeding.test() || s->writer.test())return false;
        std::error_code ec;
        return !std::filesystem::exists(path(*s),ec) && !ec;
    }
    void seed(const Record& r,const ShaderRecompiler::CompileOptions& options){
        if(!needsSeed(r) || options.dump_ir || options.emit_debug_info)return;
        auto* s=find(RecordIdentity(r));
        if(!s || s->seeding.test_and_set())return;
        auto source=ShaderRecompiler::PrepareShaderSource(r.code,options);
        if(!source.calls.empty() || source.unsupported_call_pc!=UINT32_MAX)return;
        auto fresh=ShaderRecompiler::TranslateProgram(source.decoded,options);
        publish(r,fresh);
    }
    void publish(const Record& r,Result& fresh){
        if(!r.revision || r.table_mode)return;
        auto* s=find(RecordIdentity(r));
        if(!s || s->writer.test_and_set())return;
        auto b=std::make_shared<Blob>();
        if(!GraphImage::pack(fresh.program,*b) || !write(*s,*b)){
            ++rejected;s->writer.clear();return;
        }
        ++saved;
        retain(*s,b);
    }
    bool restore(const Id& id,Result& out,bool foreground){
        auto* s=find(id);
        if(!s)return false;
        Ptr b;
        if(all){
            if(s->ready.load(std::memory_order_acquire))b=s->resident;
        }else{
            std::unique_lock lock(ram,std::try_to_lock);
            if(lock)b=s->resident;
        }
        if(!b && !foreground)b=read(*s);
        if(!b){++misses;return false;}
        Result result;
        if(!GraphImage::unpack(*b,id,result)){++rejected;return false;}
        out=std::move(result);
        (foreground?live:worker)++;
        return true;
    }
    ~IrStore(){
        {std::lock_guard lock(queue);stop=true;}
        cv.notify_one();
        if(loader.joinable())loader.join();
        report();
    }
    void report(){
        std::lock_guard lock(ram);
        std::fprintf(stderr,"IR_STORE programs=%zu packages=%zu saved=%llu worker=%llu live=%llu files_read=%llu rejected=%llu evicted=%llu misses=%llu bytes=%zu\n",
            slots.size(),packages.size(),(unsigned long long)saved.load(),(unsigned long long)worker.load(),
            (unsigned long long)live.load(),(unsigned long long)prefetched.load(),(unsigned long long)rejected.load(),
            (unsigned long long)evicted.load(),(unsigned long long)misses.load(),pools[0].used+pools[1].used);
    }
};
