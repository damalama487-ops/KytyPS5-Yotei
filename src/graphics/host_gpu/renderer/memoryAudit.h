#pragma once

#include "graphics/guest_gpu/command_processor/passCensus.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/cache/textureCache.h"
#include "graphics/host_gpu/renderer/debugSample.h"
#include "graphics/host_gpu/renderer/gpuTimer.h"
#include "graphics/host_gpu/renderer/pipeline/descriptors.h"
#include "graphics/host_gpu/renderer/renderContext.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <unordered_map>
#include <vk_mem_alloc.h>

namespace Libs::Graphics::MemoryAudit {
inline std::atomic_uint world_frame {0};

inline bool Enabled() {
	static const bool enabled = std::getenv("KYTY_MEMORY_AUDIT") != nullptr;
	return enabled;
}

inline bool GpuCalls() {
	static const bool enabled = std::getenv("KYTY_MEMORY_CALLS") != nullptr;
	return enabled;
}

inline unsigned Offset(uint32_t frame) {
	const auto world = world_frame.load(std::memory_order_relaxed);
	return world != 0 && frame >= world ? frame - world : UINT32_MAX;
}

inline bool Window() {
	return Enabled() && Offset(DebugPresentCount().load(std::memory_order_relaxed)) < 1000u
	       && Offset(DebugPresentCount().load(std::memory_order_relaxed)) >= 360u;
}

inline bool Full(uint32_t frame) {
	const auto n = Offset(frame);
	return (n >= 364u && n < 370u) || (n >= 521u && n < 527u) || (n >= 731u && n < 737u);
}

struct Allocation {
	uint64_t address = 0;
	uint64_t size = 0;
	uint64_t allocation_size = 0;
	uint32_t type = UINT32_MAX;
	uint32_t heap = UINT32_MAX;
	uint32_t properties = 0;
	uint32_t heap_flags = 0;
	uint32_t usage = 0;
	bool imported = false;
};

struct Registry {
	std::mutex mutex;
	std::unordered_map<VkBuffer, Allocation> buffers;
	std::unordered_map<VkDeviceMemory, uint32_t> imports;
};

inline Registry& RegistryForAudit() {
	static auto* data = new Registry;
	return *data;
}

inline Allocation Describe(const GraphicContext& g, uint32_t type) {
	Allocation a;
	const auto& mp = g.GetPhysicalDeviceMemoryProperties();
	if (type < mp.memoryTypeCount) {
		a.type = type;
		a.heap = mp.memoryTypes[type].heapIndex;
		a.properties = static_cast<uint32_t>(mp.memoryTypes[type].propertyFlags);
		a.heap_flags = static_cast<uint32_t>(mp.memoryHeaps[a.heap].flags);
	}
	return a;
}

inline void RememberImport(vk::DeviceMemory memory, uint32_t type) {
	if (!Enabled() || !memory) return;
	auto& data = RegistryForAudit();
	std::lock_guard lock(data.mutex);
	data.imports[static_cast<VkDeviceMemory>(memory)] = type;
}

inline void RememberBuffer(const GraphicContext& g, vk::Buffer buffer, uint64_t address, uint64_t bytes,
                           uint64_t allocated, uint32_t type, uint32_t usage,
                           vk::DeviceMemory imported = {}) {
	if (!Enabled() || !buffer) return;
	auto& data = RegistryForAudit();
	std::lock_guard lock(data.mutex);
	if (imported && type == UINT32_MAX) {
		if (const auto it = data.imports.find(static_cast<VkDeviceMemory>(imported)); it != data.imports.end())
			type = it->second;
	}
	auto entry = Describe(g, type);
	entry.address = address;
	entry.size = bytes;
	entry.allocation_size = allocated;
	entry.usage = usage;
	entry.imported = bool(imported);
	data.buffers[static_cast<VkBuffer>(buffer)] = entry;
}

inline void ForgetBuffer(vk::Buffer buffer) {
	if (!Enabled() || !buffer) return;
	auto& data = RegistryForAudit();
	std::lock_guard lock(data.mutex);
	data.buffers.erase(static_cast<VkBuffer>(buffer));
}

inline const std::string& Pass() {
	static thread_local uint16_t last = UINT16_MAX;
	static thread_local std::string name;
	const auto id = GpuTimer::t_guest_pass;
	if (id != last) {
		last = id;
		name = PassCensus::PassName(id);
		if (name.empty()) name = "-";
	}
	return name;
}

inline FILE* Output() {
	static FILE* out = [] {
		const char* path = std::getenv("KYTY_MEMORY_AUDIT");
		FILE* stream = path ? std::fopen(path, "wb") : nullptr;
		if (stream) std::setvbuf(stream, nullptr, _IOFBF, 1u << 20u);
		return stream;
	}();
	return out;
}

inline unsigned long long Hex(uint64_t n) { return static_cast<unsigned long long>(n); }

struct DispatchSample {
	uint32_t frame = 0, x = 0, y = 0, z = 0;
	uint64_t module = 0, input_bytes = 0, bda_bytes = 0;
};
inline thread_local DispatchSample pending;

inline void SetDispatch(const PreparedBindings& bind, uint32_t x, uint32_t y, uint32_t z) {
	if (!GpuCalls()) return;
	pending = {};
	const auto frame = DebugPresentCount().load(std::memory_order_relaxed);
	const auto n = Offset(frame);
	if (n < 200u || n >= 1100u) return;
	const auto& pass = Pass();
	if (pass != "CS Cloth" && pass != "Deferred Ambient>Eval non-RT Probes") return;
	const auto& prog = *bind.runtime->program;
	pending = {frame, x, y, z, prog.audit_module_hash};
	for (const auto& ir : prog.info.buffers)
		if (ir.read && ir.descriptor_index < bind.buffer_sources.size())
			pending.input_bytes += bind.buffer_sources[ir.descriptor_index].size;
	for (const auto& image : bind.images)
		if (image.image_id) pending.input_bytes += image.desc.info.data.size;
	for (const auto& range : bind.indirect_ranges)
		pending.bda_bytes += range.resident;
}

inline void Use(uint32_t frame, char kind, uint64_t hash, unsigned stage, const char* role, uint32_t slot,
                const char* access, uint64_t address, uint64_t bytes, uint64_t handle, uint64_t offset,
                const Allocation& a) {
	if (!Full(frame) && !a.imported) return;
	if (GpuTimer::t_cloth_operation != 0) {
		std::fprintf(stderr, "CLOTH_ACCESS frame=%u op=%llu queue=%u hash=%016llx role=%s slot=%u access=%s addr=%llx bytes=%llx handle=%llx offset=%llx\n",
		             frame, Hex(GpuTimer::t_cloth_operation), GpuTimer::t_guest_queue, Hex(hash), role, slot, access,
		             Hex(address), Hex(bytes), Hex(handle), Hex(offset));
	}
	if (auto* f = Output()) {
		std::fprintf(f, "R\t%u\t%s\t%c\t%016llx\t%u\t%s\t%u\t%s\t%llx\t%llx\t%llx\t%llx\t%llx\t%llx\t%u\t%u\t%x\t%x\t%u\t%u\n",
		             frame, Pass().c_str(), kind, Hex(hash), stage, role, slot, access, Hex(address),
		             Hex(bytes), Hex(handle), Hex(offset), Hex(a.address), Hex(a.allocation_size),
		             a.type, a.heap, a.properties, a.heap_flags, a.usage, unsigned(a.imported));
	}
}

inline void Buf(char kind, uint64_t hash, unsigned stage, const char* role, uint32_t slot, const char* access,
                vk::Buffer buffer, uint64_t offset, uint64_t address, uint64_t bytes) {
	if (!buffer) return;
	auto& data = RegistryForAudit();
	Allocation a;
	{
		std::lock_guard lock(data.mutex);
		if (const auto it = data.buffers.find(static_cast<VkBuffer>(buffer)); it != data.buffers.end()) a = it->second;
	}
	if (!address && a.address && offset < a.size) address = a.address + offset;
	if (bytes == VK_WHOLE_SIZE && offset < a.size) bytes = a.size - offset;
	Use(DebugPresentCount().load(std::memory_order_relaxed), kind, hash, stage, role, slot, access, address,
	    bytes, reinterpret_cast<uintptr_t>(static_cast<VkBuffer>(buffer)), offset, a);
}

inline void Img(GraphicContext& g, char kind, uint64_t hash, unsigned stage, const char* role, uint32_t slot,
                const char* access, const Image& image, uint64_t addr, uint64_t bytes,
                uint32_t mip = 0, uint32_t layer = 0) {
	const auto frame = DebugPresentCount().load(std::memory_order_relaxed);
	if (!Full(frame) || !image.backing.image) return;
	Allocation a;
	if (image.backing.allocation) {
		VmaAllocationInfo info {};
		vmaGetAllocationInfo(g.allocator, image.backing.allocation, &info);
		a = Describe(g, info.memoryType);
		a.allocation_size = info.size;
	}
	a.address = image.info.data.address;
	a.size = image.info.data.size;
	Use(frame, kind, hash, stage, role, slot, access, addr, bytes,
	    reinterpret_cast<uintptr_t>(static_cast<VkImage>(image.backing.image)), (uint64_t {mip} << 32u) | layer, a);
}

inline void Bindings(RenderContext& context, const PreparedBindings& bind, char kind,
                     uint32_t x = 0, uint32_t y = 0, uint32_t z = 0) {
	const auto& prog = *bind.runtime->program;
	const auto& snapshot = *bind.runtime->resources;
	const auto hash = prog.shader_hash;
	const auto stage = static_cast<unsigned>(prog.stage);
	const auto frame = DebugPresentCount().load(std::memory_order_relaxed);
	if (GpuTimer::t_cloth_operation != 0 && (kind == 'c' || kind == 'i')) {
		std::fprintf(stderr, "CLOTH_DISPATCH frame=%u op=%llu queue=%u hash=%016llx module=%016llx kind=%c dims=%ux%ux%u dma=%u bda=%zu complete=%u writes_complete=%u shared=%u\n",
		             frame, Hex(GpuTimer::t_cloth_operation), GpuTimer::t_guest_queue, Hex(hash), Hex(prog.audit_module_hash), kind, x, y, z,
		             unsigned(prog.info.uses_dma), bind.indirect_ranges.size(), unsigned(snapshot.indirect_ranges_complete),
		             unsigned(snapshot.indirect_writes_complete), unsigned(bind.shared_memory.buffer != nullptr));
	}
	if (Full(frame)) {
		if (auto* f = Output()) {
			std::fprintf(f, "S\t%u\t%s\t%c\t%016llx\t%u\t%u\t%u\t%u\t%u\t%zu\t%u\t%u\t%u\n",
			             frame, Pass().c_str(), kind, Hex(hash), stage, x, y, z, unsigned(prog.info.uses_dma),
			             bind.indirect_ranges.size(), unsigned(snapshot.indirect_ranges_complete),
			             unsigned(snapshot.indirect_writes_complete), unsigned(prog.info.uses_image_heap));
		}
	}
	if (Full(frame) && Pass() == "CS Cloth" && (kind == 'c' || kind == 'i')) {
		for (const auto& range: bind.indirect_ranges) {
			if (range.id) {
				auto& host = context.GetBufferCache().GetBuffer(range.id);
				Buf(kind, hash, stage, "BDA-resident", 0, range.written ? "RW" : "R",
				    host.Handle(), host.Offset(range.address), range.address, range.resident);
			}
		}
	}
	for (const auto& ir : prog.info.buffers) {
		const auto slot = ir.descriptor_index;
		if (slot >= bind.buffers.size() || slot >= bind.buffer_sources.size()) continue;
		const auto& desc = bind.buffers[slot];
		const auto& src = bind.buffer_sources[slot];
		Buf(kind, hash, stage, "V#", slot, ir.written ? (ir.read ? "RW" : "W") : "R",
		    desc.buffer, desc.offset, src.address, src.size ? src.size : desc.range);
	}
	const auto extra = [&](const char* role, const vk::DescriptorBufferInfo& desc, const char* access = "R") {
		Buf(kind, hash, stage, role, 0, access, desc.buffer, desc.offset, 0, desc.range);
	};
	extra("GDS", bind.gds, "RW");
	extra("SRT", bind.flattened_srt);
	extra("SRT-uniform", bind.flattened_srt_uniform);
	extra("shader-data", bind.shader_data_buffer);
	extra("shared", bind.shared_memory, "RW");
	if (prog.info.uses_dma) {
		const auto* b = context.GetBufferCache().GetBdaPageTableBuffer();
		Buf(kind, hash, stage, "BDA-table", 0, "R", b->Handle(), 0, 0, b->Size());
	}
	if (!Full(frame)) return;
	auto& textures = context.GetTextureCache();
	auto& g = context.GetGraphics();
	for (uint32_t slot = 0; slot < bind.images.size(); ++slot) {
		const auto& binding = bind.images[slot];
		if (!binding.image_id) continue;
		const auto* image = textures.AuditImage(binding.image_id);
		if (!image) continue;
		const auto& d = binding.desc;
		Img(g, kind, hash, stage, "T#", slot, prog.info.images[slot].written ? "RW" : "R",
		    *image, d.info.data.address, d.info.data.size, d.view_info.base_level, d.view_info.base_layer);
	}
	for (const auto id : bind.bindless_images) {
		if (!id) continue;
		const auto* image = textures.AuditImage(id);
		if (image) Img(g, kind, hash, stage, "bindless-T#", 0, "R?", *image, image->info.data.address, image->info.data.size);
	}
}
}
