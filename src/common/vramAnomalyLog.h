#ifndef KYTY_COMMON_VRAM_ANOMALY_LOG_H_
#define KYTY_COMMON_VRAM_ANOMALY_LOG_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace Common::VramAnomaly {

enum class Origin : uint8_t {
	Unknown       = 0,
	DirectSlot    = 1,
	BindlessHeap  = 2,
	BindlessTable = 3,
	Indirect      = 4,
};

struct Context {
	uint64_t shader_hash  = 0;
	uint32_t stage        = 0;
	Origin   origin       = Origin::Unknown;
	uint64_t table_addr   = 0;
	uint64_t table_offset = 0;
	uint32_t slot_index   = 0;
	uint32_t frame        = 0;
	char     marker[96] {};
};

struct ContextScope {
	Context  prev;
	bool     active = false;
	explicit ContextScope(const Context& next) noexcept;
	~ContextScope() noexcept;
	ContextScope(const ContextScope&)            = delete;
	ContextScope& operator=(const ContextScope&) = delete;
};


// Только команда GPU-потока. Вложенный dispatch восстанавливает внешний контекст.
struct Command {
    uint64_t serial, submit, pipeline;
    const char* kind;
};
struct CommandScope {
    Command prev;
    Context saved;
    bool active;
    CommandScope(const char* kind, uint64_t submit, uint64_t pipeline) noexcept;
    ~CommandScope() noexcept;
    CommandScope(const CommandScope&) = delete;
};
Command CurrentCommand() noexcept;
void Trace(const char* phase, uint64_t a=0, uint64_t b=0, uint64_t c=0, uint64_t d=0,
           const char* fields=nullptr) noexcept;
bool InAllocation() noexcept;
void WaitSample(uint64_t tick, uint64_t ns, int result) noexcept;
struct Phase {
    uint64_t start=0, last=0;
    bool active=false;
    void Begin(const char* phase, uint64_t bytes, uint64_t aux=0) noexcept;
    void Step(const char* phase, uint64_t value=0) noexcept;
    ~Phase() noexcept;
};
// Данные живут ровно до выхода из ResolveTableDescriptor / RefreshTableSlot.
struct SourceScope {
    using Emit = void (*)(const void*, uint32_t) noexcept;
    const void* data;
    Emit emit;
    SourceScope* parent;
    bool fired=false;
    SourceScope(const void*, Emit) noexcept;
    ~SourceScope() noexcept;
    SourceScope(const SourceScope&) = delete;
};
void DescribeSource(uint32_t frame) noexcept;
bool Claim(uint64_t key, uint64_t value, uint32_t frame) noexcept;

struct HeapSnapshot {
	uint64_t vram_used_bytes   = 0;
	uint64_t vram_budget_bytes = 0;
	uint64_t vram_alloc_bytes  = 0;
	uint64_t vram_block_bytes  = 0;
	uint64_t host_used_bytes   = 0;
	uint64_t host_budget_bytes = 0;
	bool     valid             = false;
};

struct TextureViewInfo {
	uint64_t                addr         = 0;
	uint64_t                size_bytes   = 0;
	uint32_t                width        = 0;
	uint32_t                height       = 0;
	uint32_t                type         = 0;
	uint32_t                dim          = 0;
	uint32_t                base_array   = 0;
	uint32_t                depth        = 0;
	uint32_t                base_level   = 0;
	uint32_t                last_level   = 0;
	uint32_t                max_mip      = 0;
	uint32_t                levels       = 0;
	uint32_t                layers       = 0;
	uint32_t                view_levels  = 0;
	uint32_t                array_shift  = 0;
	uint32_t                guest_format = 0;
	uint32_t                tile_mode    = 0;
	uint32_t                pitch        = 0;
	bool                    soft         = false;
	bool                    storage      = false;
	std::array<uint32_t, 8> words {};
};

struct ImageExpandInfo {
	uint64_t req_addr        = 0;
	uint64_t req_size        = 0;
	uint32_t req_width       = 0;
	uint32_t req_height      = 0;
	uint32_t req_depth       = 0;
	uint32_t req_levels      = 0;
	uint32_t req_layers      = 0;
	uint32_t req_guest_fmt   = 0;
	uint32_t req_tile_mode   = 0;
	uint32_t req_pitch       = 0;
	uint64_t src_addr        = 0;
	uint64_t src_size        = 0;
	uint32_t src_width       = 0;
	uint32_t src_height      = 0;
	uint32_t src_levels      = 0;
	uint32_t src_layers      = 0;
	char     src_desc[192] {};
};

struct BufferCreateInfo {
	uint64_t req_addr       = 0;
	uint64_t req_size       = 0;
	uint64_t span_addr      = 0;
	uint64_t span_size      = 0;
	uint64_t joined         = 0;
	uint64_t joined_bytes   = 0;
	uint64_t largest_joined = 0;
	bool     stream_leap    = false;
};

using HeapSnapshotFn = HeapSnapshot (*)() noexcept;
using DumpCallbackFn = void (*)(std::FILE* out, size_t top_n) noexcept;

// Fast inline check: false by default (KYTY_DIAG_VRAM_ANOMALY=0).
bool     Enabled() noexcept;
uint64_t ThresholdBytes() noexcept;

// Scalar thread_local context helpers (only mutate when Enabled()).
Context& CurrentContext() noexcept;
void     SetShaderContext(uint64_t shader_hash, uint32_t stage, uint32_t frame, const char* marker) noexcept;
void     SetOrigin(Origin origin, uint64_t table_addr, uint64_t table_offset, uint32_t slot_index) noexcept;

// Read-only callbacks registered by GraphicContext / TextureCache / BufferCache.
void RegisterHeapSnapshotCallback(HeapSnapshotFn fn) noexcept;
void RegisterTopImagesCallback(DumpCallbackFn fn) noexcept;
void RegisterTopBuffersCallback(DumpCallbackFn fn) noexcept;

// Narrow rare-path loggers (called only under [[unlikely]] threshold checks).
void RecordBigTextureView(uint32_t frame, const TextureViewInfo& info) noexcept;
void RecordBigImageExpand(uint32_t frame, const ImageExpandInfo& info) noexcept;
void RecordBigBufferCreate(uint32_t frame, const BufferCreateInfo& info) noexcept;
void RecordAllocOrDeviceError(const char* kind, const char* detail, int vk_result, uint64_t bytes) noexcept;

// Lightweight host-spill lifecycle tracker (DeviceLocal buffers that landed in non-DEVICE_LOCAL memory).
bool HasHostSpills() noexcept;
bool IsHostSpilledFast(uint64_t handle) noexcept;
void RegisterHostSpill(uint64_t handle, uint64_t guest_addr, uint64_t size_bytes, uint32_t mem_type,
                       uint32_t frame) noexcept;
void NoteHostSpillTouch(uint64_t handle, uint32_t frame) noexcept;
void NoteHostSpillDelete(uint64_t handle, uint32_t frame) noexcept;

// Crash dump (idempotent; must be called AFTER soft-fail MaybeSoftExit in assert.cpp).
void DumpOnFatal(const char* title, const char* text, const char* file, int line) noexcept;

} // namespace Common::VramAnomaly

#endif // KYTY_COMMON_VRAM_ANOMALY_LOG_H_
