#include "loader/gamePatch.h"

#include "common/assert.h"
#include "common/stringUtils.h"
#include "common/virtualMemory.h"
#include "kernel/memory.h"
#include "loader/elf.h"
#include "loader/runtimeLinker.h"
#include "loader/systemContent.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdlib>
#include <mutex>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
// GPL-2.0-only. Лабораторный отбор. Проценты относятся к порогу, не к числу частиц.
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstring>
#include <cstdlib>
namespace PF26 {
using U=uint64_t;
using I=uint32_t;
enum Mode : I { Stock, Observe, Fixed, Scale };
enum Log : I { Off, Window, Route };
struct Settings {
    Mode mode=Stock;
    Log log=Off;
    I percent=100,seed=1,shadowsOff=0;
};
inline bool number(const char* p,I bound,I& dst) noexcept {
    if(!p||!*p)return false;
    U x=0;
    for(;*p;++p){
        if(*p<'0'||*p>'9')return false;
        x=10*x+(*p-'0');
        if(x>bound)return false;
    }
    dst=I(x);return true;
}
inline bool parse(Settings& s,const char* mode,const char* log,const char* pct,const char* seed,const char* shadow) noexcept {
    if(!mode||!log||!number(pct,100,s.percent)||s.percent==0||
       !number(seed,0xffffffffu,s.seed)||!number(shadow,1,s.shadowsOff))return false;
    if(!std::strcmp(mode,"stock"))s.mode=Stock;
    else if(!std::strcmp(mode,"observe"))s.mode=Observe;
    else if(!std::strcmp(mode,"fixed"))s.mode=Fixed;
    else if(!std::strcmp(mode,"scale"))s.mode=Scale;
    else return false;
    if(!std::strcmp(log,"off"))s.log=Off;
    else if(!std::strcmp(log,"window"))s.log=Window;
    else if(!std::strcmp(log,"route"))s.log=Route;
    else return false;
    return s.mode==Fixed || (s.mode==Scale?s.percent<100:s.percent==100);
}
inline bool logRequested() noexcept {
    static const bool on=[]{
        const char* p=std::getenv("KYTY_PF_LOG");
        return p && (!std::strcmp(p,"route") || !std::strcmp(p,"window"));
    }();
    return on;
}
constexpr U Base=0x900000000ull, Branch=Base+0x1260d68, Reject=Base+0x1261153;
inline U mix(U v) noexcept {
    v=(v^(v>>30))*0xbf58476d1ce4e5b9ull;
    v=(v^(v>>27))*0x94d049bb133111ebull;
    return v^(v>>31);
}
// Локальные координаты привязки, селектор, число определений и параметр дальности.
// Адреса объектов, время, порядок и исходный результат в ключ не входят.
struct Input {
    I xyz[3]{},selector=0,count=0,distance=0;
    U key() const noexcept {
        if(!count || count>65536)return 0;
        U k=mix((U(selector)<<32)|count);
        for(I x:xyz){
            if((x&0x7fffffffu)>=0x7f800000u)return 0;
            k=mix(k^((x&0x7fffffffu)?x:0));
        }
        return mix(k^distance);
    }
};
struct Choice {
    U key=0;
    I threshold=0,random=0,used=0,limit=0,original=0,accepted=0,eligible=0;
};
inline Choice choose(Settings s,I threshold,I random,bool carry,U key) noexcept {
    Choice r{key,threshold,random,random,threshold,I(!carry),I(!carry),0};
    // Нестандартные значения, вырожденные пороги и несовпадение флагов оставляем игре.
    if(!threshold || threshold>=0x3f800000u || random>0x3f800000u || (random>threshold)!=carry)return r;
    r.eligible=1;
    if(s.mode==Observe||s.mode==Stock||(s.mode==Fixed&&!key))return r;
    if(s.mode==Fixed){
        const I bits=I(mix(key^mix(U(s.seed)+0x9e3779b97f4a7c15ull))>>40);
        r.used=std::bit_cast<I>(float(bits+1)*0x1p-24f);
    }
    if(s.percent!=100)r.limit=std::bit_cast<I>(std::bit_cast<float>(threshold)*(float(s.percent)*0.01f));
    r.accepted=I(r.used<=r.limit);
    return r;
}
inline bool match(U ip,U fault,bool armed) noexcept {return armed && ip==Branch && fault==ip;}
inline U next(const Choice& r) noexcept {return r.accepted?Branch+6:Reject;}
} // namespace PF26

namespace PF26 {
struct Bin { std::atomic<U> key{0}, count{0}; };
inline Bin bins[16384];

inline U instance(U group,U& ordinal) noexcept {
    for(U i=0;i<16384;++i) {
        auto& b=bins[(group+i)&16383];
        U empty=0;
        if(b.key.compare_exchange_strong(empty,group)||empty==group){
            ordinal=b.count.fetch_add(1);
            return mix(group+0x9e3779b97f4a7c15ull*(ordinal+1));
        }
    }
    return 0;
}

struct Summary {
    std::atomic<U> calls{}, eligible{}, original{}, accepted{}, missing{}, signature{}, used{};
    void add(const Choice& c) {
        ++calls;
        if(!c.eligible)return;
        ++eligible;
        if(!c.key)++missing;
        original+=c.original;
        accepted+=c.accepted;
        // Коммутативная сумма учитывает кратность одинаковых ключей и не зависит от порядка потоков.
        signature+=mix(c.key ^ (U(c.threshold)<<32) ^ c.accepted);
        used+=mix(c.key ^ (U(c.threshold)<<32) ^ c.used);
    }
    void report(const char* label,unsigned frame) const {
        std::fprintf(stderr,"PF_FIXED %s frame=%u calls=%llu eligible=%llu raw=%llu pass=%llu missing=%llu sig=%016llx used=%016llx\n",
            label,frame,(unsigned long long)calls.load(),(unsigned long long)eligible.load(),
            (unsigned long long)original.load(),(unsigned long long)accepted.load(),(unsigned long long)missing.load(),
            (unsigned long long)signature.load(),(unsigned long long)used.load());
    }
};
inline Summary stats[2];
inline Settings cfg{};
inline bool active=false;
inline Choice pick(bool isEarly,Input a,I threshold,I raw,bool carry) {
    U key=a.key();
    if(isEarly && key){
        U ordinal=0;
        const U group=mix(key^(U(threshold)<<32)^0x50463238ull);
        key=group?instance(group,ordinal):0;
    }
    auto c=choose(cfg,threshold,raw,carry,key);
    stats[isEarly?0:1].add(c);
    return c;
}
}
#endif

namespace Loader::GamePatch {

namespace {

constexpr uint64_t kPageSize = 0x4000;

struct Write {
	uint64_t             source_address = 0;
	uint64_t             target_address = 0;
	std::vector<uint8_t> off;
	std::vector<uint8_t> on;
};

struct Plan {
	std::string              title_id;
	std::string              version;
	std::string              process;
	std::vector<Write>       writes;
	std::vector<std::string> mod_names;
	bool                     keep_mode2 = false;
	std::vector<uint64_t>    cave_pages;
};

using Json = nlohmann::json;

std::unique_ptr<Plan> g_pending_plan;
std::vector<uint64_t> g_applied_cave_pages;

bool Fail(std::string* error, std::string message) {
	*error = std::move(message);
	return false;
}

bool ParseBytes(const std::string& text, std::vector<uint8_t>* bytes) {
	if (text.empty() || (text.size() % 2) != 0) {
		return false;
	}

	bytes->resize(text.size() / 2);
	for (size_t index = 0; index < bytes->size(); index++) {
		(*bytes)[index] = static_cast<uint8_t>(std::stoul(text.substr(index * 2, 2), nullptr, 16));
	}
	return true;
}

bool LoadPlan(const std::filesystem::path& path, Plan* plan, std::string* error) {
	std::ifstream file(path, std::ios::binary);
	if (!file) {
		return Fail(error, "could not read cheat file");
	}

	const auto root = Json::parse(file, nullptr, false);
	if (!root.is_object() || !root.contains("id") || !root.contains("version") ||
	    !root.contains("process") || !root.contains("mods")) {
		return Fail(error, "expected a GoldHEN-style mods JSON file");
	}
	plan->title_id = root["id"].get<std::string>();
	plan->version  = root["version"].get<std::string>();
	plan->process  = root["process"].get<std::string>();

	for (const auto& mod: root["mods"]) {
		if (!mod.value("enabled", true)) {
			continue;
		}
		const auto name = mod["name"].get<std::string>();
		plan->mod_names.push_back(name);
		// A mod without memory writes (the launcher's emulator-setting mods, which it passes as environment variables).
		if (!mod.contains("memory")) {
			continue;
		}
		if (mod.contains("key") && mod["key"] == "cutscene_keep_performance_mode2" && !mod["memory"].empty()) {
			plan->keep_mode2 = true;
		}
		for (const auto& entry: mod["memory"]) {
			Write write;
			write.source_address = std::stoull(entry["offset"].get<std::string>(), nullptr, 16);
			if (!ParseBytes(entry["off"].get<std::string>(), &write.off) ||
			    !ParseBytes(entry["on"].get<std::string>(), &write.on) ||
			    write.off.size() != write.on.size()) {
				return Fail(error, "invalid mod memory bytes");
			}
			plan->writes.push_back(std::move(write));
		}
	}
	return true;
}

bool ValidateGame(const Plan& plan, const Program* main_program, std::string* error) {
	if (main_program == nullptr || main_program->base_vaddr == 0) {
		return Fail(error, "main executable is not loaded");
	}
	std::string title_id;
	std::string version;
	if (!SystemContentParamSfoGetString("TITLE_ID", &title_id) ||
	    !SystemContentParamSfoGetString("APP_VER", &version) ||
	    !Common::EqualNoCase(main_program->file_name.filename().string(), plan.process) ||
	    !Common::EqualNoCase(title_id, plan.title_id) || version != plan.version) {
		return Fail(error, "cheat file does not match the loaded game");
	}
	return true;
}

void Translate(const Program& program, uint64_t source_base, uint64_t source_address,
               uint64_t* target_address) {
	if (source_address >= source_base) {
		*target_address = program.base_vaddr + source_address - source_base;
		return;
	}
	*target_address = program.base_vaddr - (source_base - source_address);
}

bool IsInsideProgram(const Program& program, uint64_t address, size_t size) {
	return size != 0 && address >= program.base_vaddr &&
	       address + size <= program.base_vaddr + program.mapped_size;
}

bool IsZero(const std::vector<uint8_t>& bytes) {
	return std::all_of(bytes.begin(), bytes.end(), [](uint8_t byte) { return byte == 0; });
}

bool TranslateAndValidate(Plan* plan, const Program& program, uint64_t source_base) {
	for (auto& write: plan->writes) {
		Translate(program, source_base, write.source_address, &write.target_address);
		if (!IsZero(write.off) &&
		    (!IsInsideProgram(program, write.target_address, write.off.size()) ||
		     std::memcmp(reinterpret_cast<const void*>(write.target_address), write.off.data(),
		                 write.off.size()) != 0)) {
			return false;
		}
	}
	return true;
}

bool Matches(Plan* plan, const Program& program, uint64_t* source_base) {
	const auto anchor = std::find_if(plan->writes.begin(), plan->writes.end(),
	                                 [](const Write& write) { return !IsZero(write.off); });
	if (anchor == plan->writes.end() || program.mapped_size < anchor->off.size()) {
		return false;
	}

	const auto* ehdr = program.elf->GetEhdr();
	const auto* phdr = program.elf->GetPhdr();
	for (Elf64_Half index = 0; index < ehdr->e_phnum; index++) {
		const auto& segment = phdr[index];
		if ((segment.p_type != PT_LOAD && segment.p_type != PT_OS_RELRO) ||
		    segment.p_filesz < anchor->off.size()) {
			continue;
		}

		const auto* begin = reinterpret_cast<const uint8_t*>(program.base_vaddr + segment.p_vaddr);
		const auto* end   = begin + segment.p_filesz;
		for (auto* current = begin; current < end;) {
			const auto* found = std::search(current, end, anchor->off.begin(), anchor->off.end());
			if (found == end) {
				break;
			}
			const auto rva = static_cast<uint64_t>(found - begin) + segment.p_vaddr;
			if (anchor->source_address >= rva) {
				*source_base = anchor->source_address - rva;
				if (TranslateAndValidate(plan, program, *source_base)) {
					return true;
				}
			}
			current = found + 1;
		}
	}
	return false;
}

void ReleaseCaves(std::vector<uint64_t>* cave_pages) {
	for (auto page = cave_pages->rbegin(); page != cave_pages->rend(); ++page) {
		EXIT_IF(!Libs::LibKernel::Memory::FreeGuestMemory(*page, kPageSize));
	}
	cave_pages->clear();
}

bool AllocateCave(Plan* plan, const Program& program, std::string* error) {
	std::vector<uint64_t> pages;
	for (const auto& write: plan->writes) {
		if (IsInsideProgram(program, write.target_address, write.off.size())) {
			continue;
		}
		if (!IsZero(write.off)) {
			return Fail(error, "non-zero write is outside the matched module");
		}

		const auto write_end = write.target_address + write.off.size();
		for (auto page = write.target_address & ~(kPageSize - 1); page < write_end;
		     page += kPageSize) {
			if (std::find(pages.begin(), pages.end(), page) == pages.end()) {
				pages.push_back(page);
			}
		}
	}

	for (const auto page: pages) {
		const auto allocated = Libs::LibKernel::Memory::AllocateRuntimeMemory(
		    page, kPageSize, Common::VirtualMemory::Mode::ExecuteReadWrite, "game_cheat_code_cave",
		    true);
		if (allocated != page) {
			if (allocated != 0) {
				Libs::LibKernel::Memory::FreeGuestMemory(allocated, kPageSize);
			}
			ReleaseCaves(&plan->cave_pages);
			return Fail(error, "could not allocate code-cave page");
		}
		plan->cave_pages.push_back(page);
	}
	return true;
}

bool ApplyWrites(Plan* plan, const Program& program, std::string* error) {
	if (!AllocateCave(plan, program, error)) {
		return false;
	}

	for (int external = 1; external >= 0; external--) {
		for (const auto& write: plan->writes) {
			if (static_cast<int>(
			        !IsInsideProgram(program, write.target_address, write.on.size())) != external) {
				continue;
			}
			// Only the bytes the mod changes: several mods may name one table row for their own fields.
			const bool whole  = IsZero(write.off);
			auto*      target = reinterpret_cast<uint8_t*>(write.target_address);
			for (size_t index = 0; index < write.on.size(); index++) {
				if (whole || write.on[index] != write.off[index]) {
					target[index] = write.on[index];
				}
			}
			if (!Common::VirtualMemory::FlushInstructionCache(write.target_address,
			                                                  write.on.size())) {
				return Fail(error, "could not finalize cheat write");
			}
		}
	}
	return true;
}

} // namespace

bool Apply(const std::filesystem::path& plan_path, Program* main_program,
           const std::vector<Program*>& programs, bool& keep_mode2) {
	keep_mode2 = false;
	Plan        plan;
	std::string error;
	if (!LoadPlan(plan_path, &plan, &error) || !ValidateGame(plan, main_program, &error)) {
		::printf("Game cheat error: %s\n", error.c_str());
		return false;
	}
	if (plan.writes.empty()) {
		return true;
	}

	const bool fixed_mode = plan.keep_mode2;
	g_pending_plan = std::make_unique<Plan>(std::move(plan));
	for (auto* program: programs) {
		if (!ApplyPending(program)) {
			return false;
		}
		if (g_pending_plan == nullptr) {
			keep_mode2 = fixed_mode && program == main_program;
			return true;
		}
	}
	::printf("Game cheat: waiting for the matching module\n");
	return true;
}

bool ApplyPending(Program* program) {
	uint64_t source_base = 0;
	if (g_pending_plan == nullptr || program == nullptr || program->elf == nullptr ||
	    !Matches(g_pending_plan.get(), *program, &source_base)) {
		return true;
	}
	::printf("Game cheat: matched %s with source base 0x%llx\n",
	         program->file_name.filename().string().c_str(),
	         static_cast<unsigned long long>(source_base));

	std::string error;
	if (!ApplyWrites(g_pending_plan.get(), *program, &error)) {
		ReleaseCaves(&g_pending_plan->cave_pages);
		g_pending_plan.reset();
		::printf("Game cheat error: %s\n", error.c_str());
		return false;
	}

	for (const auto& name: g_pending_plan->mod_names) {
		::printf("Successfully applied cheat: %s\n", name.c_str());
	}
	g_applied_cave_pages = std::move(g_pending_plan->cave_pages);
	g_pending_plan.reset();
	return true;
}


#ifdef _WIN32
namespace {
using U=uint64_t;
using I=uint32_t;
struct SceneSettings {
    U base{};
    bool village{}, clothCut{}, clothLite{}, densityCut{}, capCut{};
    I percent{100}, divisor{1},distance{100};
};
SceneSettings sceneSettings;
std::atomic<bool> ready{false};
std::atomic<uint64_t> clothLiteSkipped{0}, clothLitePassthrough{0};
struct Particle {
    U address{},parent{},config{};
    bool operator==(const Particle&) const = default;
};
Particle group[13]{};
unsigned numParticles=0;
ULONGLONG lastInit=0;
std::mutex groupLock;
// Только сборка измерения. В обработчике нет файлового вывода.
std::atomic<unsigned> pfAdds{},pfReads{},pfHits{},pfEarly{},pfCount{};

template<class T> bool ReadScene(U addr,T& result) {
    if(addr<0x40000 || addr>0xfc00000000ull-sizeof(T))return false;
    SIZE_T count{};
    return ReadProcessMemory(GetCurrentProcess(),reinterpret_cast<const void*>(addr),&result,sizeof(T),&count) && count==sizeof(T);
}
bool InScene(){
    U value=0;
    return ReadScene(sceneSettings.base+0x06b6e1e0,value) && value!=0;
}
bool GroupN(U addr,bool init) {
    // PF28. Проверяем всю сигнатуру при создании и при использовании.
    Particle p{addr}; U parentType{}; I count{},radius{},index{},scale{},pos[3]{};
    unsigned char type{},attached{},on{};
    if(!ReadScene(addr+48,p.config)||!p.config||!ReadScene(addr+64,p.parent)||!p.parent||
       !ReadScene(p.config+152,count)||count!=5||!ReadScene(p.config+196,radius)||radius!=std::bit_cast<I>(60000.f)||
       !ReadScene(p.parent,parentType)||parentType!=sceneSettings.base+0x1cd0038||
       !ReadScene(p.config+192,type)||type!=138||!ReadScene(addr+224,index)||index!=0xffffffffu||
       !ReadScene(addr+228,attached)||attached!=1||!ReadScene(addr+408,scale)||scale!=0x3f800000u||
       !ReadScene(addr+412,on)||on!=1||!ReadScene(addr+272,pos)||(pos[0]|pos[1]|pos[2]))return false;
    std::lock_guard lock(groupLock);
    const auto now=GetTickCount64();
    if(init) {
        if(now-lastInit>2000 || (numParticles && group[0].config!=p.config))numParticles=0;
        lastInit=now;
        if(numParticles>13)return false;
        for(unsigned j=0;j<numParticles;j++)if(group[j]==p)return false;
        if(numParticles<13)group[numParticles]=p;
        ++numParticles;
        pfCount.store(numParticles,std::memory_order_relaxed);
        pfAdds.fetch_add(1,std::memory_order_relaxed);
        return false;
    }
    // Village создаёт и активирует объекты партиями. После сброса хвост массива устарел.
    pfReads.fetch_add(1,std::memory_order_relaxed);
    if(numParticles==0 || numParticles>13)return false;
    if(numParticles<13 && now-lastInit>2000)return false;
    for(unsigned j=0;j<numParticles;j++)if(group[j]==p){
        if(numParticles<13)pfEarly.fetch_add(1,std::memory_order_relaxed);
        pfHits.fetch_add(1,std::memory_order_relaxed);
        return true;
    }
    return false;
}
}
// Вызывается только по уже включённой диагностике BC_STAGE.
static std::atomic_bool pf28FinalReported{false};
void Pf28Report(unsigned frame) {
    if((frame&63u)!=0)return;
    if(PF26::active) {
        PF26::stats[0].report("early",frame);
        PF26::stats[1].report("late",frame);
    }
    std::fprintf(stderr,"PF28_PREFIX frame=%u adds=%u n=%u reads=%u hits=%u early=%u\n",
                 frame,pfAdds.load(),pfCount.load(),pfReads.load(),pfHits.load(),pfEarly.load());
}
void Pf28ReportFinal(unsigned frame) {
    if(pf28FinalReported.exchange(true, std::memory_order_acq_rel)) return;
    if(PF26::active) {
        PF26::stats[0].report("early",frame);
        PF26::stats[1].report("late",frame);
    }
    std::fprintf(stderr,"PF28_PREFIX frame=%u adds=%u n=%u reads=%u hits=%u early=%u\n",
                 frame,pfAdds.load(),pfCount.load(),pfReads.load(),pfHits.load(),pfEarly.load());
    std::fflush(stderr);
}
#endif
void ConfigureScene(Program* main) {
#ifdef _WIN32
    ready=false;
    Plan plan{};
    plan.title_id="PPSA26344"; plan.version="02.002.000";plan.process="eboot.bin";
    std::string err;
    if(!main||g_pending_plan||!ValidateGame(plan,main,&err))return;
    auto option=[](const char* key,unsigned fallback){
        const auto* v=std::getenv(key); if(!v||!*v)return fallback;
        unsigned n=0;for(;*v;++v){if(*v<'0'||*v>'9'||n>100)return fallback;n=n*10+unsigned(*v-'0');}return n;
    };
    SceneSettings cfg{};
    cfg.base=main->base_vaddr;
    cfg.village=option("KYTY_PF28_VILLAGE",0)==1;
    cfg.clothCut=option("KYTY_CLOTH_CUT_ZERO",0)==1;
    cfg.clothLite=option("KYTY_CLOTH_CUT_LITE",0)==1;
    cfg.densityCut=option("KYTY_PARTICLE_DENSITY_CUT",0)==1;
    cfg.capCut=option("KYTY_PARTICLE_LIMIT_CUT",0)==1;
    cfg.percent=option("KYTY_PARTICLE_DENSITY",100);
    cfg.divisor=option("KYTY_PARTICLE_LIMIT_DIV",1);
    cfg.distance=option("KYTY_CLOTH_DISTANCE",100);
    if(cfg.distance!=25&&cfg.distance!=50&&cfg.distance!=75)cfg.distance=100;
    if(cfg.percent>100)cfg.percent=100;
    if(cfg.divisor!=2&&cfg.divisor!=4&&cfg.divisor!=8)cfg.divisor=1;
    auto site=[&](U offset,const char* before) {
        Write w{};w.source_address=offset;
        if(!ParseBytes(before,&w.off)||w.off.size()<2)return false;
        w.on=w.off;w.on[0]=0x0f;w.on[1]=0x0b;
        plan.writes.push_back(std::move(w));return true;
    };
    if(cfg.village&&(!site(0x125ddfc,"0f8491000000")||!site(0x125e295,"75df")))return;
    if(cfg.percent!=100&&(!site(0x12554bf,"c5fa1000")||!site(0x1255e2a,"c5fa1000")))return;
    if(cfg.divisor!=1&&!site(0x125112c,"418b83c0000000"))return;
    if(cfg.clothCut&&!site(0xaf3755,"0f8545010000"))return;
    if(cfg.clothLite&&!site(0xaf0c5b,"c5f810155d89fa00"))return;
    if(cfg.distance!=100&&!site(0xaf37ed,"c5f25993e8000000"))return;
    const char* mode=std::getenv("KYTY_PF_MODE");
    const bool fixed=mode && std::strcmp(mode,"fixed")==0;
    if(fixed){
        auto env=[](const char* k){return std::getenv(k);};
        auto& f=PF26::cfg;
        if(!cfg.village || !PF26::parse(f,mode,env("KYTY_PF_LOG"),env("KYTY_PF_PERCENT"),
                env("KYTY_PF_SEED"),env("KYTY_PF_SHADOW_OFF")) || f.percent!=100 || f.shadowsOff ||
                f.log!=PF26::Off || option("KYTY_PF_EARLY",0)!=1)return;
        if(!site(0x125e3db,"0f8295feffff") || !site(0x1260d68,"0f82e5030000"))return;
    }
    if(plan.writes.empty())return;
    if(!TranslateAndValidate(&plan,*main,0)){std::fprintf(stderr,"SCENE_OPTIONS incompatible, stock\n");return;}
    if(!ApplyWrites(&plan,*main,&err))EXIT("Scene configuration failed\n");
    PF26::active=fixed;
    if(fixed)std::fprintf(stderr,"PF_FIXED active=1 early=1 late=1 seed=%u pct=100 shadow_off=0\n",PF26::cfg.seed);
    static const bool regExit = []{ std::at_quick_exit([]{ Pf28ReportFinal(0); }); std::atexit([]{ Pf28ReportFinal(0); }); return true; }();
    (void)regExit;
    clothLiteSkipped.store(0,std::memory_order_relaxed);
    clothLitePassthrough.store(0,std::memory_order_relaxed);
    numParticles=0;sceneSettings=cfg;ready=true;
    std::fprintf(stderr,"SCENE_OPTIONS PF28=%u density=%u limit_div=%u cloth_cut=%u cloth_lite=%u distance=%u\n",
                 unsigned(cfg.village),cfg.percent,cfg.divisor,unsigned(cfg.clothCut),unsigned(cfg.clothLite),cfg.distance);
#endif
}
bool SceneInstruction(uint64_t pc,void* context) {
#ifdef _WIN32
    if(!ready.load()||!context)return false;
    auto& c=*static_cast<CONTEXT*>(context);
    if(c.Rip!=pc)return false;
    const auto& cfg=sceneSettings;
    const auto r=pc-cfg.base;
    const bool zero=(c.EFlags&64u)!=0;
    if(PF26::active && (r==0x125e3db || r==0x1260d68)){
        const bool early=r==0x125e3db;
        const U anchor=early?c.Rbx:c.R13;
        U config=c.R15;
        PF26::Input a{};
        a.selector=early?0xffffffffu:I(c.R14);
        if(!anchor || (early && !ReadScene(anchor+48,config)) || !config ||
           !ReadScene(anchor+272,a.xyz) || !ReadScene(config+152,a.count) ||
           !ReadScene(config+196,a.distance))a.count=0;
        const auto choice=PF26::pick(early,a,I(c.Xmm1.Low),I(c.Xmm0.Low),(c.EFlags&1)!=0);
        c.Rip=choice.accepted?pc+6:cfg.base+(early?0x125e276:0x1261153);
        return true;
    }
    if(cfg.village&&r==0x125ddfc){
        GroupN(c.Rbx,true);c.Rip=cfg.base+(zero?0x125de93:0x125de02);return true;
    }
    if(cfg.village&&r==0x125e295){
        c.Rip=cfg.base+((!zero||GroupN(c.Rbx,false))?0x125e276:0x125e297);return true;
    }
    if(cfg.clothCut&&r==0xaf3755){
        c.Rip=cfg.base+(InScene()?0xaf387a:zero?0xaf375b:0xaf38a0);return true;
    }
    if(cfg.clothLite&&r==0xaf0c5b){
        if(InScene()){
            U used=0, slotCheck[2]{};
            if(!ReadScene(c.Rbp-0x98,used)||used==0||!ReadScene(c.Rax,slotCheck))return false;
            --used;
            std::memcpy(reinterpret_cast<void*>(c.Rbp-0x98),&used,sizeof(used));
            const U zeros[2]{0,0};
            std::memcpy(reinterpret_cast<void*>(c.Rax),zeros,sizeof(zeros));
            c.R11=c.R14;
            c.Rip=cfg.base+0xaefc5e;
            clothLiteSkipped.fetch_add(1,std::memory_order_relaxed);
            return true;
        }
        U val[2]{};
        if(!ReadScene(cfg.base+0x1a995c0,val))return false;
        c.Xmm2.Low=val[0];
        c.Xmm2.High=std::bit_cast<int64_t>(val[1]);
        c.Rip+=8;
        clothLitePassthrough.fetch_add(1,std::memory_order_relaxed);
        return true;
    }
    if(cfg.divisor!=1&&r==0x125112c){
        I n=0;if(!ReadScene(c.R11+0xc0,n))return false;
        if(n&&(!cfg.capCut||InScene()))n=std::max(1u,n/cfg.divisor);
        c.Rax=n;c.Rip+=7;return true;
    }
    if(cfg.percent!=100&&(r==0x12554bf||r==0x1255e2a)){
        float value=0;if(!ReadScene(c.Rax,value))return false;
        if(!cfg.densityCut||InScene())value*=float(cfg.percent)*0.01f;
        c.Xmm0.High=0;c.Xmm0.Low=std::bit_cast<I>(value);c.Rip+=4;return true;
    }
    if(cfg.distance!=100&&r==0xaf37ed){
        float dist=0;if(!ReadScene(c.Rbx+0xe8,dist))return false;
        const float k=std::bit_cast<float>(I(c.Xmm1.Low));
        c.Xmm2=c.Xmm1;
        c.Xmm2.Low=(c.Xmm2.Low&0xffffffff00000000ull)|std::bit_cast<I>(k*dist*(float(cfg.distance)*0.01f));
        c.Rip+=8;return true;
    }
#endif
    return false;
}

void Clear() {
#ifdef _WIN32
	if (ready.load() && sceneSettings.clothLite) {
		std::fprintf(stderr, "CLOTH_CUT_LITE_SUMMARY skipped_bvh=%llu passthrough=%llu\n",
		             static_cast<unsigned long long>(clothLiteSkipped.load(std::memory_order_relaxed)),
		             static_cast<unsigned long long>(clothLitePassthrough.load(std::memory_order_relaxed)));
	}
	ready=false;
#endif
	if (g_pending_plan != nullptr) {
		ReleaseCaves(&g_pending_plan->cave_pages);
	}
	g_pending_plan.reset();
	ReleaseCaves(&g_applied_cave_pages);
}

} // namespace Loader::GamePatch
