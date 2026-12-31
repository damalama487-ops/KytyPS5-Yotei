#include "common/vramAnomalyLog.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>

#if defined(_WIN32)
#include <process.h>
#define KYTY_GETPID() static_cast<unsigned long>(_getpid())
#else
#include <unistd.h>
#define KYTY_GETPID() static_cast<unsigned long>(getpid())
#endif

namespace Common::VramAnomaly {

namespace {

constexpr size_t kRingSize     = 256;
constexpr size_t kMaxDedupKeys = 512;
constexpr size_t kEntryBufSize = 4096;

struct RingEntry {
	uint64_t seq      = 0;
	uint64_t epoch_ms = 0;
	uint32_t frame    = 0;
	char     json[kEntryBufSize] {};
};

struct HostSpillEntry {
	uint64_t guest_addr        = 0;
	uint64_t size_bytes        = 0;
	uint32_t mem_type          = 0;
	uint32_t born_frame        = 0;
	uint32_t first_touch_frame = 0;
	uint32_t last_touch_frame  = 0;
	uint64_t touched_frames    = 0;
};

constexpr size_t      kFastHostSpillSlots = 16;
std::atomic<uint32_t> g_host_spill_count {0};
std::atomic<uint64_t> g_host_spill_fast[kFastHostSpillSlots] {};
std::atomic<uint32_t> g_host_spill_overflow {0};
std::atomic<uint32_t> g_host_spill_create_logs {0};

struct State {
	std::mutex                                   mutex;
	std::unordered_map<uint64_t, HostSpillEntry> host_spills;
	std::FILE*     log_file = nullptr;
	std::string    log_path;
	bool           log_init_attempted = false;
	RingEntry      ring[kRingSize] {};
	uint64_t       seq = 0;
    uint64_t file_bytes=0;
	std::set<std::tuple<uint8_t, uint64_t, std::array<uint32_t, 8>>> dedup;
	std::atomic<HeapSnapshotFn> heap_cb {nullptr};
	std::atomic<DumpCallbackFn> images_cb {nullptr};
	std::atomic<DumpCallbackFn> buffers_cb {nullptr};
	std::atomic_flag            crash_dumped = ATOMIC_FLAG_INIT;
};

State& GetState() noexcept {
	static State s;
	return s;
}

thread_local Context g_ctx {};
thread_local Command current {};
thread_local SourceScope* source=nullptr;
thread_local unsigned depth=0;
thread_local HeapSnapshot last_snapshot{};
thread_local uint64_t wait_command=0;
struct History {
    Command commands[16]{};
    unsigned cursor=0;
    struct Seen { uint64_t key,value; uint32_t frame; } recent[256]{};
};
thread_local History history;
uint64_t ClockNs() noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}


struct ConfigValues {
	bool     enabled         = false;
	uint64_t threshold_bytes = uint64_t {256} << 20u;
	uint32_t threshold_mib   = 256u;
};

const ConfigValues& GetConfig() noexcept {
	static const ConfigValues cfg = [] {
		ConfigValues c;
		if (const char* env = std::getenv("KYTY_DIAG_VRAM_ANOMALY");
		    env != nullptr && env[0] != '\0' && env[0] != '0') {
			c.enabled = true;
		}
		if (const char* thr = std::getenv("KYTY_DIAG_VRAM_ANOMALY_MIB");
		    thr != nullptr && thr[0] != '\0') {
			const unsigned long parsed = std::strtoul(thr, nullptr, 10);
			if (parsed >= 16ul && parsed <= 16384ul) {
				c.threshold_mib   = static_cast<uint32_t>(parsed);
				c.threshold_bytes = uint64_t {parsed} << 20u;
			}
		}
		return c;
	}();
	return cfg;
}

uint64_t NowEpochMs() noexcept {
	using namespace std::chrono;
	return static_cast<uint64_t>(duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

void FormatTimestamp(char* buf, size_t len) noexcept {
	const std::time_t now = std::time(nullptr);
	std::tm           tm_buf {};
#if defined(_WIN32)
	localtime_s(&tm_buf, &now);
#else
	localtime_r(&now, &tm_buf);
#endif
	std::strftime(buf, len, "%Y%m%d-%H%M%S", &tm_buf);
}

const char* OriginName(Origin o) noexcept {
	switch (o) {
	case Origin::DirectSlot:    return "direct_slot";
	case Origin::BindlessHeap:  return "bindless_heap";
	case Origin::BindlessTable: return "bindless_table";
	case Origin::Indirect:      return "indirect";
	default:                    return "unknown";
	}
}

void EscapeJson(const char* src, char* dst, size_t dst_len) noexcept {
	if (dst_len == 0) return;
	if (src == nullptr) {
		dst[0] = '\0';
		return;
	}
	size_t out = 0;
	for (size_t i = 0; src[i] != '\0' && out + 2 < dst_len; ++i) {
		const unsigned char ch = static_cast<unsigned char>(src[i]);
		if (ch == '"' || ch == '\\') {
			if (out + 3 >= dst_len) break;
			dst[out++] = '\\';
			dst[out++] = static_cast<char>(ch);
		} else if (ch == '\n') {
			if (out + 3 >= dst_len) break;
			dst[out++] = '\\';
			dst[out++] = 'n';
		} else if (ch == '\r') {
			if (out + 3 >= dst_len) break;
			dst[out++] = '\\';
			dst[out++] = 'r';
		} else if (ch == '\t') {
			if (out + 3 >= dst_len) break;
			dst[out++] = '\\';
			dst[out++] = 't';
		} else if (ch >= 0x20 && ch < 0x7f) {
			dst[out++] = static_cast<char>(ch);
		} else {
			dst[out++] = '?';
		}
	}
	dst[out] = '\0';
}

std::string MakeLogFilePath(const char* prefix, const char* ext) noexcept {
	char ts[32] {};
	FormatTimestamp(ts, sizeof(ts));
	char name[128] {};
	std::snprintf(name, sizeof(name), "%s-%s-%lu.%s", prefix, ts, KYTY_GETPID(), ext);
	std::error_code ec;
	const auto      logs_dir = std::filesystem::path("_Logs");
	if (std::filesystem::is_directory(logs_dir, ec)) {
		return (logs_dir / name).string();
	}
	std::filesystem::create_directories(logs_dir, ec);
	if (!ec && std::filesystem::is_directory(logs_dir, ec)) {
		return (logs_dir / name).string();
	}
	return std::string(name);
}

void EnsureLogOpenedLocked(State& s) noexcept {
	if (s.log_init_attempted) return;
	s.log_init_attempted = true;
	s.log_path           = MakeLogFilePath("vram-anomaly", "jsonl");
	s.log_file           = std::fopen(s.log_path.c_str(), "ab");
	std::fprintf(stderr, "DIAG_VRAM_ANOMALY enabled=1 threshold_MiB=%u log=%s\n",
	             GetConfig().threshold_mib, s.log_file != nullptr ? s.log_path.c_str() : "<open_failed>");
	std::fflush(stderr);
}

HeapSnapshot CaptureHeapLocked(const State& s) noexcept {
	if (const auto cb = s.heap_cb.load(std::memory_order_acquire); cb != nullptr) {
		return cb();
	}
	return {};
}

void PushAndWriteLocked(State& s, uint32_t frame, const char* json_line) noexcept {
	EnsureLogOpenedLocked(s);
	const uint64_t seq = ++s.seq;
	RingEntry&     dst = s.ring[(seq - 1u) % kRingSize];
	dst.seq            = seq;
	dst.epoch_ms       = NowEpochMs();
	dst.frame          = frame;
	std::snprintf(dst.json, sizeof(dst.json), "%s", json_line);
    if (s.log_file && s.file_bytes >= (4u << 20)) {
        std::fclose(s.log_file);
        s.log_file = nullptr;
        s.file_bytes=0;
        char previous[256]{};
        std::snprintf(previous,sizeof previous,"%s.prev",s.log_path.c_str());
        std::remove(previous);
        if (!std::rename(s.log_path.c_str(),previous)) s.log_file=std::fopen(s.log_path.c_str(),"wb");
        if (!s.log_file) std::fprintf(stderr,"VRAM_ANOMALY rotation failed\n");
    }
	if (s.log_file != nullptr) {
		std::fprintf(s.log_file, "%s\n", json_line);
        s.file_bytes+=std::strlen(json_line)+1;
		std::fflush(s.log_file);
	}
}

void WriteCrashDumpImpl(const char* reason, const char* detail, const char* file, int line, int vk_result,
                        uint64_t err_bytes) noexcept {
	State& s = GetState();
	if (s.crash_dumped.test_and_set(std::memory_order_acq_rel)) {
		return;
	}
	const std::string dump_path = MakeLogFilePath("vram-crash-dump", "log");
	std::FILE*        f         = std::fopen(dump_path.c_str(), "wb");
	const uint64_t    now_ms    = NowEpochMs();
	const Context     ctx       = g_ctx;
	// В аварийном обработчике не заходим в аллокатор повторно.
	const auto        images_cb = s.images_cb.load(std::memory_order_acquire);
	const auto        buffers_cb = s.buffers_cb.load(std::memory_order_acquire);
	const HeapSnapshot snap = last_snapshot; // last successful sample on this thread

	auto write_header = [&](std::FILE* out) {
		char ts[32] {};
		FormatTimestamp(ts, sizeof(ts));
		std::fprintf(out, "=== KYTY VRAM ANOMALY CRASH DUMP ===\n");
		std::fprintf(out, "time=%s pid=%lu\n", ts, KYTY_GETPID());
		std::fprintf(out, "reason=%s\n", reason != nullptr ? reason : "");
		std::fprintf(out, "detail=%s\n", detail != nullptr ? detail : "");
		if (file != nullptr) {
			std::fprintf(out, "location=%s:%d\n", file, line);
		}
		if (vk_result != 0 || err_bytes != 0) {
			std::fprintf(out, "vk_result=%d requested_bytes=0x%llx (%.1f MiB)\n", vk_result,
			             static_cast<unsigned long long>(err_bytes),
			             static_cast<double>(err_bytes) / (1024.0 * 1024.0));
		}
		std::fprintf(out, "frame=%u shader=0x%016llx stage=%u origin=%s table=0x%016llx+0x%llx slot=%u marker=%s\n",
		             ctx.frame, static_cast<unsigned long long>(ctx.shader_hash), ctx.stage,
		             OriginName(ctx.origin), static_cast<unsigned long long>(ctx.table_addr),
		             static_cast<unsigned long long>(ctx.table_offset), ctx.slot_index, ctx.marker);
		if (snap.valid) {
			std::fprintf(out,
			             "last_sample_vram_used_MiB=%.1f vram_budget_MiB=%.1f vram_alloc_MiB=%.1f vram_block_MiB=%.1f host_used_MiB=%.1f host_budget_MiB=%.1f\n",
			             static_cast<double>(snap.vram_used_bytes) / (1024.0 * 1024.0),
			             static_cast<double>(snap.vram_budget_bytes) / (1024.0 * 1024.0),
			             static_cast<double>(snap.vram_alloc_bytes) / (1024.0 * 1024.0),
			             static_cast<double>(snap.vram_block_bytes) / (1024.0 * 1024.0),
			             static_cast<double>(snap.host_used_bytes) / (1024.0 * 1024.0),
			             static_cast<double>(snap.host_budget_bytes) / (1024.0 * 1024.0));
		} else {
			std::fprintf(out, "vram_snapshot=unavailable\n");
		}
	};

	if (f != nullptr) {
		write_header(f);
		std::fprintf(f, "\n--- Recent VRAM Anomalies (ring buffer) ---\n");
		if (s.mutex.try_lock()) {
			const uint64_t total = s.seq;
			const uint64_t start = total > kRingSize ? (total - kRingSize) : 0u;
			std::fprintf(f, "total_recorded=%llu showing=%llu\n",
			             static_cast<unsigned long long>(total),
			             static_cast<unsigned long long>(total - start));
			for (uint64_t i = start; i < total; ++i) {
				const RingEntry& e = s.ring[i % kRingSize];
				const long long  age_ms = static_cast<long long>(now_ms) - static_cast<long long>(e.epoch_ms);
				std::fprintf(f, "[seq=%llu age_ms=%lld frame=%u] %s\n",
				             static_cast<unsigned long long>(e.seq), age_ms, e.frame, e.json);
			}
			s.mutex.unlock();
		} else {
			std::fprintf(f, "(skipped: anomaly log mutex held by faulting thread)\n");
		}
		std::fprintf(f, "\n--- Top 15 Live Images ---\n");
		if (images_cb != nullptr) {
			images_cb(f, 15u);
		} else {
			std::fprintf(f, "(no callback registered)\n");
		}
		std::fprintf(f, "\n--- Top 15 Live Buffers ---\n");
		if (buffers_cb != nullptr) {
			buffers_cb(f, 15u);
		} else {
			std::fprintf(f, "(no callback registered)\n");
		}
		std::fflush(f);
		std::fclose(f);
	}

	std::fprintf(stderr, "VRAM_CRASH_DUMP written=%s reason=%s vram_used_MiB=%.1f vram_budget_MiB=%.1f frame=%u shader=0x%016llx\n",
	             f != nullptr ? dump_path.c_str() : "<open_failed>",
	             reason != nullptr ? reason : "",
	             static_cast<double>(snap.vram_used_bytes) / (1024.0 * 1024.0),
	             static_cast<double>(snap.vram_budget_bytes) / (1024.0 * 1024.0),
	             ctx.frame, static_cast<unsigned long long>(ctx.shader_hash));
	std::fflush(stderr);
}

} // namespace


Command CurrentCommand() noexcept { return current; }
CommandScope::CommandScope(const char* kind,uint64_t submit,uint64_t key) noexcept : active(Enabled()) {
    if (!active) return;
    static std::atomic<uint64_t> serial{0};
    prev=current;
    saved=g_ctx;
    g_ctx={};
    current={serial.fetch_add(1,std::memory_order_relaxed)+1,submit,key,kind};
    history.commands[history.cursor++%16]=current;
}
CommandScope::~CommandScope() noexcept {
    if (active) { current=prev; g_ctx=saved; }
}
SourceScope::SourceScope(const void* ptr,Emit callback) noexcept : data(ptr),emit(callback),parent(source) {
    source=this;
}
SourceScope::~SourceScope() noexcept { source=parent; }
bool Claim(uint64_t key,uint64_t value,uint32_t frame) noexcept {
    auto& s=history.recent[((key>>2)^value^(value>>20))%256];
    if (s.key==key && s.value==value && uint32_t(frame-s.frame)<120 && (key||value)) return false;
    s={key,value,frame};
    return true;
}
void DescribeSource(uint32_t frame) noexcept {
    if (source && !source->fired) {
        source->fired=true;
        source->emit(source->data,frame);
    }
}
bool InAllocation() noexcept { return depth!=0; }
void Trace(const char* phase,uint64_t a,uint64_t b,uint64_t c,uint64_t d,const char* fields) noexcept {
    if (!Enabled()) return;
    static thread_local bool busy=false;
    if (busy) return;
    busy=true;
    auto& s=GetState();
    // Never call into VMA under the log mutex. No allocation callback on wait/failure paths.
    const auto heap=depth && std::strcmp(phase,"wait") && std::strcmp(phase,"image_error")
                   ? CaptureHeapLocked(s) : HeapSnapshot{};
    if (heap.valid) last_snapshot=heap;
    char line[kEntryBufSize],marker[200];
    EscapeJson(g_ctx.marker,marker,sizeof marker);
    using U=unsigned long long;
    const int n=std::snprintf(line,sizeof line,
        "{\"kind\":\"TRACE\",\"phase\":\"%s\",\"ts_ms\":%llu,\"ns\":%llu,\"cmd\":%llu,"
        "\"op\":\"%s\",\"submit\":%llu,\"pipeline\":\"%llx\",\"shader\":\"%llx\",\"frame\":%u,"
        "\"marker\":\"%s\",\"origin\":\"%s\",\"table\":\"%llx\",\"off\":%llu,\"index\":%u,"
        "\"a\":%llu,\"b\":%llu,\"c\":%llu,\"d\":%llu,\"heap_valid\":%d,"
        "\"usage\":%llu,\"budget\":%llu,\"allocated\":%llu,\"blocks\":%llu,\"host\":%llu%s}",
        phase,U(NowEpochMs()),U(ClockNs()),U(current.serial),current.kind?current.kind:"unknown",
        U(current.submit),U(current.pipeline),U(g_ctx.shader_hash),g_ctx.frame,marker,
        OriginName(g_ctx.origin),U(g_ctx.table_addr),U(g_ctx.table_offset),g_ctx.slot_index,
        U(a),U(b),U(c),U(d),int(heap.valid),U(heap.vram_used_bytes),U(heap.vram_budget_bytes),
        U(heap.vram_alloc_bytes),U(heap.vram_block_bytes),U(heap.host_used_bytes),fields?fields:"");
    if (n>0 && size_t(n)<sizeof line) {
        std::scoped_lock lock(s.mutex);
        PushAndWriteLocked(s,g_ctx.frame,line);
    }
    busy=false;
}
void WaitSample(uint64_t tick,uint64_t ns,int result) noexcept {
    if (wait_command || depth) {
        Trace("wait",tick,ns,static_cast<uint32_t>(result),wait_command);
        wait_command=0;
    }
}
void Phase::Begin(const char* phase,uint64_t bytes,uint64_t aux) noexcept {
    if (!Enabled() || active) return;
    active=true;
    ++depth;
    wait_command=current.serial;
    Trace(phase,bytes,aux);
    last=start=ClockNs();
}
void Phase::Step(const char* phase,uint64_t value) noexcept {
    if (!active) return;
    const auto now=ClockNs();
    Trace(phase,now-last,now-start,value);
    last=ClockNs();
}
Phase::~Phase() noexcept {
    if (active) { Step("phase_exit",depth); --depth; }
}

ContextScope::ContextScope(const Context& next) noexcept {
	if (!Enabled()) return;
	prev   = g_ctx;
	g_ctx  = next;
	active = true;
}

ContextScope::~ContextScope() noexcept {
	if (active) {
		g_ctx = prev;
	}
}

bool Enabled() noexcept {
	return GetConfig().enabled;
}

uint64_t ThresholdBytes() noexcept {
	return GetConfig().threshold_bytes;
}

Context& CurrentContext() noexcept {
	return g_ctx;
}

void SetShaderContext(uint64_t shader_hash, uint32_t stage, uint32_t frame, const char* marker) noexcept {
	if (!Enabled()) return;
	g_ctx.shader_hash  = shader_hash;
	g_ctx.stage        = stage;
	g_ctx.frame        = frame;
	g_ctx.origin       = Origin::Unknown;
	g_ctx.table_addr   = 0;
	g_ctx.table_offset = 0;
	g_ctx.slot_index   = 0;
	if (marker != nullptr) {
		std::snprintf(g_ctx.marker, sizeof(g_ctx.marker), "%s", marker);
	} else {
		g_ctx.marker[0] = '\0';
	}
}

void SetOrigin(Origin origin, uint64_t table_addr, uint64_t table_offset, uint32_t slot_index) noexcept {
	if (!Enabled()) return;
	g_ctx.origin       = origin;
	g_ctx.table_addr   = table_addr;
	g_ctx.table_offset = table_offset;
	g_ctx.slot_index   = slot_index;
}

void RegisterHeapSnapshotCallback(HeapSnapshotFn fn) noexcept {
	GetState().heap_cb.store(fn, std::memory_order_release);
}

void RegisterTopImagesCallback(DumpCallbackFn fn) noexcept {
	GetState().images_cb.store(fn, std::memory_order_release);
}

void RegisterTopBuffersCallback(DumpCallbackFn fn) noexcept {
	GetState().buffers_cb.store(fn, std::memory_order_release);
}

static void EmitHistory() noexcept {
    char text[1550]{};
    size_t off=0;
    for (unsigned n=0;n<16;n++) {
        const auto& op=history.commands[(history.cursor+n)%16];
        if (!op.serial) continue;
        const int count=std::snprintf(text+off,sizeof(text)-off,"%s%llu/%s/%llx",off?" ":"",
                                      (unsigned long long)op.serial,op.kind,(unsigned long long)op.pipeline);
        if (count<=0 || size_t(count)>=sizeof(text)-off) return;
        off+=count;
    }
    char fields[1600];
    std::snprintf(fields,sizeof fields,",\"commands\":\"%s\"",text);
    Trace("history",0,0,0,0,fields);
}

void RecordBigTextureView(uint32_t frame, const TextureViewInfo& info) noexcept {
	if (!Enabled()) return;
	if (Claim(g_ctx.table_addr + g_ctx.table_offset,info.size_bytes ^ info.addr ^ info.words[4] ^ (uint64_t(info.words[6])<<32),frame)) {
        EmitHistory();
        DescribeSource(frame);
    }
    State& s = GetState();
	std::unique_lock lock(s.mutex);
	if (s.dedup.size() >= kMaxDedupKeys) s.dedup.clear();
	if (!s.dedup.emplace(uint8_t {1}, info.addr, info.words).second) {
		return;
	}
	const Context      ctx  = g_ctx;
	lock.unlock();
	const HeapSnapshot snap = CaptureHeapLocked(s);
	lock.lock();
	char               marker_esc[192] {};
	EscapeJson(ctx.marker, marker_esc, sizeof(marker_esc));
	char line[kEntryBufSize] {};
	std::snprintf(
	    line, sizeof(line),
	    "{\"kind\":\"BIG_TEX_VIEW\",\"ts_ms\":%llu,\"frame\":%u,\"addr\":\"0x%llx\",\"mib\":%.1f,"
	    "\"w\":%u,\"h\":%u,\"type\":%u,\"dim\":%u,\"base_array\":%u,\"depth\":%u,\"base_level\":%u,"
	    "\"last_level\":%u,\"max_mip\":%u,\"levels\":%u,\"layers\":%u,\"view_levels\":%u,\"array_shift\":%u,"
	    "\"guest_fmt\":%u,\"tile\":%u,\"pitch\":%u,\"soft\":%d,\"storage\":%d,"
	    "\"words\":\"%08x %08x %08x %08x %08x %08x %08x %08x\","
	    "\"shader\":\"0x%016llx\",\"stage\":%u,\"origin\":\"%s\",\"table\":\"0x%llx\",\"table_off\":\"0x%llx\","
	    "\"slot\":%u,\"marker\":\"%s\",\"vram_used_mib\":%.1f,\"vram_budget_mib\":%.1f,\"host_used_mib\":%.1f}",
	    static_cast<unsigned long long>(NowEpochMs()), frame,
	    static_cast<unsigned long long>(info.addr),
	    static_cast<double>(info.size_bytes) / (1024.0 * 1024.0),
	    info.width, info.height, info.type, info.dim, info.base_array, info.depth, info.base_level,
	    info.last_level, info.max_mip, info.levels, info.layers, info.view_levels, info.array_shift,
	    info.guest_format, info.tile_mode, info.pitch, info.soft ? 1 : 0, info.storage ? 1 : 0,
	    info.words[0], info.words[1], info.words[2], info.words[3],
	    info.words[4], info.words[5], info.words[6], info.words[7],
	    static_cast<unsigned long long>(ctx.shader_hash), ctx.stage, OriginName(ctx.origin),
	    static_cast<unsigned long long>(ctx.table_addr), static_cast<unsigned long long>(ctx.table_offset),
	    ctx.slot_index, marker_esc,
	    static_cast<double>(snap.vram_used_bytes) / (1024.0 * 1024.0),
	    static_cast<double>(snap.vram_budget_bytes) / (1024.0 * 1024.0),
	    static_cast<double>(snap.host_used_bytes) / (1024.0 * 1024.0));
	PushAndWriteLocked(s, frame, line);
	std::fprintf(stderr, "VRAM_ANOMALY kind=BIG_TEX_VIEW frame=%u addr=0x%llx MiB=%.1f shader=0x%016llx origin=%s vram=%.0f/%.0fMiB\n",
	             frame, static_cast<unsigned long long>(info.addr),
	             static_cast<double>(info.size_bytes) / (1024.0 * 1024.0),
	             static_cast<unsigned long long>(ctx.shader_hash), OriginName(ctx.origin),
	             static_cast<double>(snap.vram_used_bytes) / (1024.0 * 1024.0),
	             static_cast<double>(snap.vram_budget_bytes) / (1024.0 * 1024.0));
	std::fflush(stderr);
}

void RecordBigImageExpand(uint32_t frame, const ImageExpandInfo& info) noexcept {
	if (!Enabled()) return;
	State& s = GetState();
	std::unique_lock lock(s.mutex);
	const std::array<uint32_t, 8> key_words {
	    static_cast<uint32_t>(info.req_size & 0xffffffffu),
	    static_cast<uint32_t>(info.req_size >> 32u),
	    static_cast<uint32_t>(info.src_size & 0xffffffffu),
	    info.req_levels, info.req_layers, info.src_levels, info.src_layers, info.req_guest_fmt,
	};
	if (s.dedup.size() >= kMaxDedupKeys) s.dedup.clear();
	if (!s.dedup.emplace(uint8_t {2}, info.req_addr, key_words).second) {
		return;
	}
	const Context      ctx  = g_ctx;
	lock.unlock();
	const HeapSnapshot snap = CaptureHeapLocked(s);
	lock.lock();
	const double       ratio = info.src_size > 0 ? static_cast<double>(info.req_size) / static_cast<double>(info.src_size) : 0.0;
	char               marker_esc[192] {};
	char               src_esc[256] {};
	EscapeJson(ctx.marker, marker_esc, sizeof(marker_esc));
	EscapeJson(info.src_desc, src_esc, sizeof(src_esc));
	char line[kEntryBufSize] {};
	std::snprintf(
	    line, sizeof(line),
	    "{\"kind\":\"BIG_IMAGE_EXPAND\",\"ts_ms\":%llu,\"frame\":%u,\"addr\":\"0x%llx\","
	    "\"req_mib\":%.1f,\"src_mib\":%.1f,\"ratio\":%.2f,\"req_ext\":\"%ux%ux%u L%u x%u\","
	    "\"src_ext\":\"%ux%u L%u x%u\",\"guest_fmt\":%u,\"tile\":%u,\"pitch\":%u,"
	    "\"shader\":\"0x%016llx\",\"origin\":\"%s\",\"table\":\"0x%llx\",\"slot\":%u,"
	    "\"marker\":\"%s\",\"src\":\"%s\",\"vram_used_mib\":%.1f,\"vram_budget_mib\":%.1f}",
	    static_cast<unsigned long long>(NowEpochMs()), frame,
	    static_cast<unsigned long long>(info.req_addr),
	    static_cast<double>(info.req_size) / (1024.0 * 1024.0),
	    static_cast<double>(info.src_size) / (1024.0 * 1024.0), ratio,
	    info.req_width, info.req_height, info.req_depth, info.req_levels, info.req_layers,
	    info.src_width, info.src_height, info.src_levels, info.src_layers,
	    info.req_guest_fmt, info.req_tile_mode, info.req_pitch,
	    static_cast<unsigned long long>(ctx.shader_hash), OriginName(ctx.origin),
	    static_cast<unsigned long long>(ctx.table_addr), ctx.slot_index, marker_esc, src_esc,
	    static_cast<double>(snap.vram_used_bytes) / (1024.0 * 1024.0),
	    static_cast<double>(snap.vram_budget_bytes) / (1024.0 * 1024.0));
	PushAndWriteLocked(s, frame, line);
	std::fprintf(stderr, "VRAM_ANOMALY kind=BIG_IMAGE_EXPAND frame=%u addr=0x%llx %.1f->%.1fMiB (%.1fx) shader=0x%016llx origin=%s vram=%.0f/%.0fMiB\n",
	             frame, static_cast<unsigned long long>(info.req_addr),
	             static_cast<double>(info.src_size) / (1024.0 * 1024.0),
	             static_cast<double>(info.req_size) / (1024.0 * 1024.0), ratio,
	             static_cast<unsigned long long>(ctx.shader_hash), OriginName(ctx.origin),
	             static_cast<double>(snap.vram_used_bytes) / (1024.0 * 1024.0),
	             static_cast<double>(snap.vram_budget_bytes) / (1024.0 * 1024.0));
	std::fflush(stderr);
}

void RecordBigBufferCreate(uint32_t frame, const BufferCreateInfo& info) noexcept {
	if (!Enabled()) return;
	State& s = GetState();
	std::unique_lock lock(s.mutex);
	const std::array<uint32_t, 8> key_words {
	    static_cast<uint32_t>(info.span_size & 0xffffffffu),
	    static_cast<uint32_t>(info.span_size >> 32u),
	    static_cast<uint32_t>(info.req_size & 0xffffffffu),
	    static_cast<uint32_t>(info.joined & 0xffffffffu),
	    info.stream_leap ? 1u : 0u, 0u, 0u, 0u,
	};
	if (s.dedup.size() >= kMaxDedupKeys) s.dedup.clear();
	if (!s.dedup.emplace(uint8_t {3}, info.span_addr, key_words).second) {
		return;
	}
	const Context      ctx  = g_ctx;
	lock.unlock();
	const HeapSnapshot snap = CaptureHeapLocked(s);
	lock.lock();
	char               marker_esc[192] {};
	EscapeJson(ctx.marker, marker_esc, sizeof(marker_esc));
	char line[kEntryBufSize] {};
	std::snprintf(
	    line, sizeof(line),
	    "{\"kind\":\"BIG_BUF_CREATE\",\"ts_ms\":%llu,\"frame\":%u,\"req_addr\":\"0x%llx\","
	    "\"req_mib\":%.1f,\"span_addr\":\"0x%llx\",\"span_mib\":%.1f,\"joined\":%llu,"
	    "\"joined_mib\":%.1f,\"largest_mib\":%.1f,\"stream_leap\":%d,\"shader\":\"0x%016llx\","
	    "\"origin\":\"%s\",\"marker\":\"%s\",\"vram_used_mib\":%.1f,\"vram_budget_mib\":%.1f}",
	    static_cast<unsigned long long>(NowEpochMs()), frame,
	    static_cast<unsigned long long>(info.req_addr),
	    static_cast<double>(info.req_size) / (1024.0 * 1024.0),
	    static_cast<unsigned long long>(info.span_addr),
	    static_cast<double>(info.span_size) / (1024.0 * 1024.0),
	    static_cast<unsigned long long>(info.joined),
	    static_cast<double>(info.joined_bytes) / (1024.0 * 1024.0),
	    static_cast<double>(info.largest_joined) / (1024.0 * 1024.0),
	    info.stream_leap ? 1 : 0,
	    static_cast<unsigned long long>(ctx.shader_hash), OriginName(ctx.origin), marker_esc,
	    static_cast<double>(snap.vram_used_bytes) / (1024.0 * 1024.0),
	    static_cast<double>(snap.vram_budget_bytes) / (1024.0 * 1024.0));
	PushAndWriteLocked(s, frame, line);
	std::fprintf(stderr, "VRAM_ANOMALY kind=BIG_BUF_CREATE frame=%u span=0x%llx MiB=%.1f joined=%llu leap=%d shader=0x%016llx vram=%.0f/%.0fMiB\n",
	             frame, static_cast<unsigned long long>(info.span_addr),
	             static_cast<double>(info.span_size) / (1024.0 * 1024.0),
	             static_cast<unsigned long long>(info.joined), info.stream_leap ? 1 : 0,
	             static_cast<unsigned long long>(ctx.shader_hash),
	             static_cast<double>(snap.vram_used_bytes) / (1024.0 * 1024.0),
	             static_cast<double>(snap.vram_budget_bytes) / (1024.0 * 1024.0));
	std::fflush(stderr);
}

void RecordAllocOrDeviceError(const char* kind, const char* detail, int vk_result, uint64_t bytes) noexcept {
	if (!Enabled()) return;
	{
		State& s = GetState();
		if (s.mutex.try_lock()) {
			const Context      ctx  = g_ctx;
			const HeapSnapshot snap = last_snapshot;
			char               detail_esc[224] {};
			EscapeJson(detail, detail_esc, sizeof(detail_esc));
			char line[kEntryBufSize] {};
			std::snprintf(
			    line, sizeof(line),
			    "{\"kind\":\"%s\",\"ts_ms\":%llu,\"frame\":%u,\"vk_result\":%d,\"bytes\":%llu,"
			    "\"detail\":\"%s\",\"shader\":\"0x%016llx\",\"vram_used_mib\":%.1f,\"vram_budget_mib\":%.1f}",
			    kind != nullptr ? kind : "VK_ERROR",
			    static_cast<unsigned long long>(NowEpochMs()), ctx.frame, vk_result,
			    static_cast<unsigned long long>(bytes), detail_esc,
			    static_cast<unsigned long long>(ctx.shader_hash),
			    static_cast<double>(snap.vram_used_bytes) / (1024.0 * 1024.0),
			    static_cast<double>(snap.vram_budget_bytes) / (1024.0 * 1024.0));
			PushAndWriteLocked(s, ctx.frame, line);
			s.mutex.unlock();
		}
	}
	WriteCrashDumpImpl(kind != nullptr ? kind : "VK_ERROR", detail, nullptr, 0, vk_result, bytes);
}

bool HasHostSpills() noexcept {
	return g_host_spill_count.load(std::memory_order_relaxed) != 0u;
}

bool IsHostSpilledFast(uint64_t handle) noexcept {
	if (handle == 0 || g_host_spill_count.load(std::memory_order_relaxed) == 0u) return false;
	if (g_host_spill_overflow.load(std::memory_order_acquire) != 0u) return true;
	for (size_t i = 0; i < kFastHostSpillSlots; ++i) {
		if (g_host_spill_fast[i].load(std::memory_order_relaxed) == handle) return true;
	}
	return false;
}

static void RebuildFastHostSpillSlotsLocked(const State& s) noexcept {
	size_t idx = 0;
	for (const auto& [h, _entry]: s.host_spills) {
		if (idx >= kFastHostSpillSlots) break;
		g_host_spill_fast[idx++].store(h, std::memory_order_release);
	}
	while (idx < kFastHostSpillSlots) {
		g_host_spill_fast[idx++].store(0u, std::memory_order_release);
	}
}

void RegisterHostSpill(uint64_t handle, uint64_t guest_addr, uint64_t size_bytes, uint32_t mem_type,
                       uint32_t frame) noexcept {
	if (handle == 0) return;
	State& s = GetState();
	std::scoped_lock lock(s.mutex);
	auto [it, inserted] =
	    s.host_spills.emplace(handle, HostSpillEntry {guest_addr, size_bytes, mem_type, frame, 0u, 0u, 0u});
	if (!inserted) {
		it->second = HostSpillEntry {guest_addr, size_bytes, mem_type, frame, 0u, 0u, 0u};
	}
	if (g_host_spill_overflow.load(std::memory_order_relaxed) == 0u) {
		bool   present   = false;
		size_t free_slot = kFastHostSpillSlots;
		for (size_t i = 0; i < kFastHostSpillSlots; ++i) {
			const uint64_t cur = g_host_spill_fast[i].load(std::memory_order_relaxed);
			if (cur == handle) {
				present = true;
				break;
			}
			if (cur == 0u && free_slot == kFastHostSpillSlots) {
				free_slot = i;
			}
		}
		if (!present) {
			if (free_slot < kFastHostSpillSlots) {
				g_host_spill_fast[free_slot].store(handle, std::memory_order_release);
			} else {
				g_host_spill_overflow.fetch_add(1u, std::memory_order_release);
			}
		}
	}
	g_host_spill_count.store(static_cast<uint32_t>(s.host_spills.size()), std::memory_order_relaxed);
	if (g_host_spill_create_logs.fetch_add(1, std::memory_order_relaxed) < 64u) {
		std::fprintf(stderr, "VRAM_HOST_SPILL kind=create frame=%u addr=0x%llx MiB=%.1f memType=%u\n",
		             frame, static_cast<unsigned long long>(guest_addr),
		             static_cast<double>(size_bytes) / (1024.0 * 1024.0), mem_type);
		std::fflush(stderr);
	}
	if (Enabled()) {
		char line[kEntryBufSize] {};
		std::snprintf(
		    line, sizeof(line),
		    "{\"kind\":\"HOST_SPILL_CREATE\",\"ts_ms\":%llu,\"frame\":%u,\"handle\":\"0x%llx\","
		    "\"addr\":\"0x%llx\",\"mib\":%.1f,\"mem_type\":%u}",
		    static_cast<unsigned long long>(NowEpochMs()), frame, static_cast<unsigned long long>(handle),
		    static_cast<unsigned long long>(guest_addr), static_cast<double>(size_bytes) / (1024.0 * 1024.0),
		    mem_type);
		PushAndWriteLocked(s, frame, line);
	}
}

void NoteHostSpillTouch(uint64_t handle, uint32_t frame) noexcept {
	if (handle == 0 || !HasHostSpills()) return;
	State& s = GetState();
	std::scoped_lock lock(s.mutex);
	const auto it = s.host_spills.find(handle);
	if (it == s.host_spills.end()) return;
	auto& e = it->second;
	if (e.touched_frames != 0 && e.last_touch_frame == frame) return;
	if (e.touched_frames == 0) e.first_touch_frame = frame;
	e.last_touch_frame = frame;
	const uint64_t n = ++e.touched_frames;
	const bool milestone = (n == 1u || n == 10u || n == 60u || n == 300u || (n > 300u && n % 600u == 0u));
	if (!milestone) return;
	std::fprintf(stderr, "VRAM_HOST_SPILL kind=use frame=%u addr=0x%llx MiB=%.1f memType=%u touched_frames=%llu\n",
	             frame, static_cast<unsigned long long>(e.guest_addr),
	             static_cast<double>(e.size_bytes) / (1024.0 * 1024.0), e.mem_type,
	             static_cast<unsigned long long>(n));
	std::fflush(stderr);
	if (Enabled()) {
		char line[kEntryBufSize] {};
		std::snprintf(
		    line, sizeof(line),
		    "{\"kind\":\"HOST_SPILL_USE\",\"ts_ms\":%llu,\"frame\":%u,\"handle\":\"0x%llx\","
		    "\"addr\":\"0x%llx\",\"mib\":%.1f,\"mem_type\":%u,\"touched_frames\":%llu}",
		    static_cast<unsigned long long>(NowEpochMs()), frame, static_cast<unsigned long long>(handle),
		    static_cast<unsigned long long>(e.guest_addr), static_cast<double>(e.size_bytes) / (1024.0 * 1024.0),
		    e.mem_type, static_cast<unsigned long long>(n));
		PushAndWriteLocked(s, frame, line);
	}
}

void NoteHostSpillDelete(uint64_t handle, uint32_t frame) noexcept {
	if (handle == 0 || !HasHostSpills()) return;
	State& s = GetState();
	std::scoped_lock lock(s.mutex);
	const auto it = s.host_spills.find(handle);
	if (it == s.host_spills.end()) return;
	const HostSpillEntry e = it->second;
	s.host_spills.erase(it);
	for (size_t i = 0; i < kFastHostSpillSlots; ++i) {
		if (g_host_spill_fast[i].load(std::memory_order_relaxed) == handle) {
			g_host_spill_fast[i].store(0u, std::memory_order_release);
		}
	}
	if (g_host_spill_overflow.load(std::memory_order_relaxed) != 0u &&
	    s.host_spills.size() <= kFastHostSpillSlots) {
		RebuildFastHostSpillSlotsLocked(s);
		g_host_spill_overflow.store(0u, std::memory_order_release);
	}
	g_host_spill_count.store(static_cast<uint32_t>(s.host_spills.size()), std::memory_order_relaxed);
	std::fprintf(
	    stderr,
	    "VRAM_HOST_SPILL kind=delete addr=0x%llx MiB=%.1f memType=%u born=%u first_use=%u last_use=%u death=%u touched_frames=%llu\n",
	    static_cast<unsigned long long>(e.guest_addr), static_cast<double>(e.size_bytes) / (1024.0 * 1024.0),
	    e.mem_type, e.born_frame, e.first_touch_frame, e.last_touch_frame, frame,
	    static_cast<unsigned long long>(e.touched_frames));
	std::fflush(stderr);
	if (Enabled()) {
		char line[kEntryBufSize] {};
		std::snprintf(
		    line, sizeof(line),
		    "{\"kind\":\"HOST_SPILL_DELETE\",\"ts_ms\":%llu,\"frame\":%u,\"handle\":\"0x%llx\","
		    "\"addr\":\"0x%llx\",\"mib\":%.1f,\"mem_type\":%u,\"born\":%u,\"first_use\":%u,"
		    "\"last_use\":%u,\"death\":%u,\"touched_frames\":%llu}",
		    static_cast<unsigned long long>(NowEpochMs()), frame, static_cast<unsigned long long>(handle),
		    static_cast<unsigned long long>(e.guest_addr), static_cast<double>(e.size_bytes) / (1024.0 * 1024.0),
		    e.mem_type, e.born_frame, e.first_touch_frame, e.last_touch_frame, frame,
		    static_cast<unsigned long long>(e.touched_frames));
		PushAndWriteLocked(s, frame, line);
	}
}

void DumpOnFatal(const char* title, const char* text, const char* file, int line) noexcept {
	if (!Enabled()) return;
	WriteCrashDumpImpl(title != nullptr ? title : "FATAL", text, file, line, 0, 0);
}

} // namespace Common::VramAnomaly
