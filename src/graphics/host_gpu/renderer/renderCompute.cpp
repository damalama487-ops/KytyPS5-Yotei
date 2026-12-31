// Modified 2026-12-20: DLFAIL restore compute image layouts, bindings and hazard barrier on NGX failure (GPL-2.0-only).
#include "common/vramAnomalyLog.h"
#include "graphics/host_gpu/renderer/memoryAudit.h"
#include "common/slowFrame.h" // KYTY_TRACE_SLOW_FRAMES (diagnostic)
#include "common/r3Diagnostics.h"
#include "graphics/host_gpu/renderer/perfCounters.h"
#include "graphics/host_gpu/renderer/cleanDraws.h"
#include "graphics/host_gpu/renderer/debugSample.h"
#include "graphics/host_gpu/renderer/image/imageView.h"
#include "graphics/host_gpu/renderer/refCapture.h"
#include "graphics/host_gpu/renderer/renderComputeTrace.h"
#include "graphics/guest_gpu/chunkLead.h"
#include "graphics/host_gpu/renderer/twinDispatch.h"
#include "graphics/host_gpu/renderer/gpuTimer.h"
#include "graphics/host_gpu/renderer/scaleChainTrace.h"
#include "graphics/host_gpu/renderer/dlss/dlssNgxBridge.h"
#include "graphics/host_gpu/renderer/dlss/dlssFsr3Parser.h"
#include "graphics/presentation/streamlineDlss.h"
#include "graphics/host_gpu/gpuCheckpoints.h"
#include "common/assert.h"
#include "common/common.h"
#include "common/computeOptFlags.h"
#include "common/cutsceneVisualFlags.h"
#include "common/debugCounters.h"
#include "common/emulatorConfig.h"
#include "common/envRead.h"
#include "common/logging/log.h"
#include "common/onceValue.h"
#include "common/profiler.h"
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/renderer/cache/streamBuffer.h"
#include <cstring>
#include <optional>
#include "common/threads.h"
#include "graphics/guest_gpu/chunkCensus.h"
#include "graphics/guest_gpu/gpu_defs.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/guest_gpu/hardwareContext.h"
#include "graphics/guest_gpu/pm4.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/drawRepeat.h"
#include "graphics/host_gpu/renderer/image/imageInfo.h"
#include "graphics/host_gpu/renderer/pipeline/descriptors.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/host_gpu/renderer/pipeline/shaderResourceBarrier.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/shader.h"
#include "kernel/memory.h"
#include "graphics/host_gpu/renderer/pipeline/decalGate.h"
#include "kernel/pthread.h"
#include "libs/errno.h"

#include <algorithm>
#include <cctype>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <span>
#include <vector>

#include "common/gateLight.h"
namespace Libs::Graphics {
static bool FillSourcesDisjoint(std::span<const ShaderRecompiler::IR::DescriptorValue> sources,
                                 GuestRange destination, uint32_t output_buffer = UINT32_MAX) {
	for (uint32_t i = 0; i < sources.size(); ++i) {
		if (i == output_buffer) continue;
		const auto source = DecodeNativeDescriptor<ShaderBufferResource>(sources[i]);
		const auto bytes  = source.GetSize();
		if (source.Base48() < destination.End() && destination.address < source.Base48() + bytes)
			return false;
	}
	return true;
}

// KYTY_FIX_HTILE_RMW_CLEAR (default on, user-approved; =0 turns it off; ported from peepostarexx/KytyPS5 dbeff606): a dispatch
// that reads and rewrites one depth surface's HTile in place (Ghost of Yotei clears each shadow map's HTile so, shader
// b25b01ff1361e795) still runs, but the clear is recorded for the next draw. UpdateComputeMetaClears never takes a
// read metadata buffer, so the shadow maps were never cleared and every caster failed the depth test (no moonlight).
static void RecordHtileRewriteClear(TextureCache& cache, const ShaderComputeInputInfo& input) {
	static constinit Common::OnceValue<bool> enabled_once;
	const bool enabled = enabled_once.Get([] {
		const char* value = std::getenv("KYTY_FIX_HTILE_RMW_CLEAR");
		const bool  on    = value == nullptr || value[0] != '0';
		if (on) std::fprintf(stderr, "FIX_HTILE_RMW_CLEAR enabled" "\n");
		return on;
	});
	const auto& program   = *input.stage.program;
	const auto& resources = *input.stage.resources;
	if (!enabled || program.info.has_bitwise_xor) return;
	const auto count = std::min(program.info.buffers.size(), resources.buffers.size());
	uint64_t   meta  = 0;
	uint64_t   meta_size = 0;
	for (size_t i = 0; i < count; i++) {
		if (!program.info.buffers[i].written) continue;
		const auto descriptor = DecodeNativeDescriptor<ShaderBufferResource>(resources.buffers[i]);
		// KYTY_FIX_HTILE_SLICE_CLEAR: also a write inside a layered HTILE (one layer's clear).
		if (!cache.IsMetaOrInside(descriptor.Base48())) continue;
		// Several metadata surfaces, or a write-only clear (UpdateComputeMetaClears handles that one).
		if (meta != 0 || !program.info.buffers[i].read) return;
		meta      = descriptor.Base48();
		meta_size = descriptor.GetSize();
	}
	if (meta != 0 && cache.ClearMetaRmw(meta, meta_size, program.shader_hash)) {
        if (ShadowWatch::on()) ShadowWatch::record("HTILE",meta,meta_size,0,0,program.shader_hash);
		static std::atomic<uint32_t> logged {0};
		if (logged.fetch_add(1, std::memory_order_relaxed) < 16u) {
			std::fprintf(stderr, "HTILE_RMW_CLEAR hash=%016llx meta=0x%llx frame=%u" "\n",
			             static_cast<unsigned long long>(program.shader_hash), static_cast<unsigned long long>(meta),
			             DebugPresentCount().load());
		}
	}
}

void RenderExecutor::UpdateComputeMetaClears(const ShaderComputeInputInfo& input,
                                            const CommandBuffer&          buffer) {
	const auto& program   = *input.stage.program;
	const auto& resources = *input.stage.resources;
	if (resources.buffers.size() != program.info.buffers.size()) {
		EXIT("compute runtime buffer count does not match shader metadata\n");
	}
	auto& cache = buffer.GetContext().GetTextureCache();
	for (uint32_t i = 0; i < program.info.buffers.size(); i++) {
		const auto& resource   = program.info.buffers[i];
		const auto  descriptor = DecodeNativeDescriptor<ShaderBufferResource>(resources.buffers[i]);
		// Reads and transforms of metadata do not establish a clear state.
		if ((!resource.written || resource.read) && cache.IsMeta(descriptor.Base48())) {
			return;
		}
		// KYTY_FIX_HTILE_SLICE_CLEAR: the same inside a layered HTILE (a layer's read or read-modify-write).
		if ((!resource.written || resource.read) && TextureCache::HtileSliceClearMode() != 0u &&
		    cache.IsMetaOrInside(descriptor.Base48())) {
			if (!resource.written) cache.NoteMetaReadGuard(descriptor.Base48(), program.shader_hash);
			return;
		}
	}

	if (!program.info.has_bitwise_xor) {
		for (uint32_t i = 0; i < program.info.buffers.size(); i++) {
			const auto& resource = program.info.buffers[i];
			if (resource.written) {
				const auto descriptor =
				    DecodeNativeDescriptor<ShaderBufferResource>(resources.buffers[i]);
				(void)cache.ClearMetaWrite(descriptor.Base48(), descriptor.GetSize());
			}
		}
	}
}

bool ResolveComputeBufferFill(const ShaderComputeInputInfo& input, uint32_t group_x,
                              uint32_t group_y, uint32_t group_z, uint32_t mode,
                              ShaderBufferResource& resolved_descriptor, uint32_t& resolved_clear,
                              uint64_t& resolved_size) {
	const auto& resources = *input.stage.resources;
	const auto& fill      = resources.uniform_fill;
	if (fill.kind != ShaderRecompiler::IR::UniformFillKind::Buffer) {
		return false;
	}
	const auto element_size = fill.words * sizeof(uint32_t);
	const auto descriptor =
	    DecodeNativeDescriptor<ShaderBufferResource>(resources.buffers[fill.resource]);
	constexpr std::array formats {
	    Prospero::BufferFormat::k32UInt, Prospero::BufferFormat::k32_32UInt,
	    Prospero::BufferFormat::k32_32_32UInt, Prospero::BufferFormat::k32_32_32_32UInt};
	// Offset-or-swizzle bounds do not describe the element range proved by the shader.
	if (descriptor.Stride() != element_size || descriptor.Format() != formats[fill.words - 1] ||
	    descriptor.SwizzleEnabled() || descriptor.IndexStride() != 0 || descriptor.AddTid() ||
	    descriptor.OutOfBounds() == 3 || descriptor.Base48() == 0) {
		return false;
	}
	if (input.threads_num[0] == 0 || input.threads_num[0] != fill.group_stride[0] ||
	    input.threads_num[1] != 1 || input.threads_num[2] != 1 || group_x == 0 || group_y != 1 ||
	    group_z != 1 || mode != (input.dispatch_thread_dimensions ? 0x61u : 0x41u)) {
		return false;
	}
	const uint64_t invocations = input.dispatch_thread_dimensions
	                                 ? group_x
	                                 : static_cast<uint64_t>(group_x) * input.threads_num[0];
	const auto     size        = descriptor.GetSize();
	// (Upstream 9202bddad also accepts bounded fills, resources.uniform_fill.bounded_elements from its pattern-fill
	// recognizer; our resource tracking does not produce them.)
	if (invocations != descriptor.NumRecords() || size == 0 || size > UINT32_MAX ||
	    (input.dispatch_thread_dimensions &&
	     (group_x % input.threads_num[0] != 0 || input.dispatch_threads_num[0] != group_x ||
	      input.dispatch_threads_num[1] != 1 || input.dispatch_threads_num[2] != 1))) {
		return false;
	}
	if (!FillSourcesDisjoint(resources.buffers, {descriptor.Base48(), size}, fill.resource))
		return false;
	resolved_descriptor = descriptor;
	resolved_clear      = fill.value;
	resolved_size       = size;
	return true;
}

bool RenderExecutor::TryConsumeComputeImageClear(const ShaderComputeInputInfo& input,
                                                CommandBuffer& command, uint32_t group_x,
                                                uint32_t group_y, uint32_t group_z, uint32_t mode) {
	const auto& program   = *input.stage.program;
	const auto& resources = *input.stage.resources;
	const auto& fill      = resources.uniform_fill;
	auto&       cache     = command.GetContext().GetTextureCache();
	if (fill.kind == ShaderRecompiler::IR::UniformFillKind::Image) {
		if (mode != 0x41u || input.dispatch_thread_dimensions || fill.value > 255 ||
		    input.threads_num[2] != 1)
			return false;
		const auto  descriptor = DecodeNativeDescriptor<ShaderTextureResource>(resources.images[0]);
		const auto& resource   = program.info.images[0];
		if (descriptor.IsNull() || descriptor.Format() != Prospero::BufferFormat::k8UInt ||
		    descriptor.Type() != Prospero::ImageType::kColor2DArray || descriptor.MetaCompress() ||
		    descriptor.WriteCompress() || descriptor.BaseLevel() > descriptor.LastLevel() ||
		    descriptor.BaseLevel() > descriptor.MaxMip() ||
		    descriptor.BaseArray5() > descriptor.Depth() || descriptor.DstSelX() != 4)
			return false;
		const std::array extents {
		    std::max(1u, (descriptor.Width5() + 1u) >> descriptor.BaseLevel()),
		    std::max(1u, (descriptor.Height5() + 1u) >> descriptor.BaseLevel()),
		    descriptor.Depth() - descriptor.BaseArray5() + 1u};
		const std::array groups {group_x, group_y, group_z};
		for (uint32_t axis = 0; axis < 3; ++axis) {
			const uint64_t threads = input.threads_num[axis];
			// Guest image writes outside the descriptor dimensions are discarded. Only the
			// final workgroup may extend beyond the selected image view.
			if (threads == 0 || threads != fill.group_stride[axis] ||
			    groups[axis] != (extents[axis] + threads - 1) / threads ||
			    groups[axis] * threads > UINT32_MAX) return false;
		}
		const auto  binding     = ResolveTexture(resource, resources.images[0]);
		const auto& destination = binding.desc.info.data;
		if (!FillSourcesDisjoint(resources.buffers, destination)) return false;
		std::scoped_lock lock {cache.m_lock};
		const auto&      image = cache.GetImage(binding.image_id);
		const auto&      view  = binding.desc.view_info;
		if (image.backing.format != vk::Format::eD32SfloatS8Uint || image.info.samples != 1 ||
		    image.info.stencil != destination || view.base_level >= image.backing.mip_levels ||
		    view.base_layer >= image.backing.layers || view.layer_count != extents[2] ||
		    view.layer_count > image.backing.layers - view.base_layer ||
		    std::max(1u, image.info.extent.width >> view.base_level) != extents[0] ||
		    std::max(1u, image.info.extent.height >> view.base_level) != extents[1]) return false;
		const vk::ImageSubresourceRange range {vk::ImageAspectFlagBits::eStencil, view.base_level,
		                                       1, view.base_layer, view.layer_count};
		vk::ClearValue clear {};
		clear.depthStencil = vk::ClearDepthStencilValue {0.0f, fill.value};
		cache.ClearImage(command, binding.image_id, image.backing.format, range, clear);
		return true;
	}
	ShaderBufferResource descriptor;
	uint32_t             packed_clear = 0;
	uint64_t             size         = 0;
	if (!ResolveComputeBufferFill(input, group_x, group_y, group_z, mode, descriptor, packed_clear,
	                              size)) {
		return false;
	}
	// Upstream 4059179e9 (TryConsumeComputeFill) also replaces a proven fill without an image backing by a buffer
	// fill of guest memory; not taken (the dispatch runs, so our metadata fill tracking sees it as before).
	if (!cache.ClearImageFromBuffer(command, descriptor.Base48(), size, packed_clear)) {
		return false;
	}
	static std::atomic<uint32_t> logged_clears {0};
	if (logged_clears.fetch_add(1, std::memory_order_relaxed) < 32) {
		LOGF("GraphicsRenderDispatchDirect: compute image clear shader=0x%016" PRIx64
		     " addr=0x%016" PRIx64 " size=0x%016" PRIx64 " value=0x%08" PRIx32 "\n",
		     input.stage.program->shader_hash, descriptor.Base48(), size, packed_clear);
	}
	return true;
}

static void BindSharedMemory(RenderContext& context, ShaderComputeInputInfo& input,
                             PreparedBindings& bindings, uint64_t indirect_args = 0) {
	if (input.stage.program->bindings.descriptor_counts[
	        static_cast<size_t>(ShaderRecompiler::IR::DescriptorBindingKind::SharedMemory)] == 0) {
		return;
	}
	auto& cache = context.GetBufferCache();
	// LDS has no contents to preserve between dispatches. The existing shader hazard
	// barriers also order other users of this GPU-only utility buffer.
	auto& storage = cache.GetUtilityBuffer(MemoryUsage::DeviceLocal);
	const auto limit = std::min<uint64_t>(storage.Size(),
	    context.GetGraphics().GetPhysicalDeviceProperties().limits.maxStorageBufferRange);
	if (indirect_args != 0) {
		// Arguments a previous dispatch just wrote are not read back (each read drains the GPU); the LDS storage is bound at
		// its full size instead.
		if (cache.IsRegionGpuModified(indirect_args, sizeof(vk::DispatchIndirectCommand))) {
			bindings.shared_memory = {storage.Handle(), 0, limit & ~uint64_t {3}};
			return;
		}
		PerfReasonScope reason(PerfReason::IndirectArgs);
		cache.ReadMemory(indirect_args, sizeof(vk::DispatchIndirectCommand));
		Libs::LibKernel::Memory::ReadGuestPlain(input.workgroup_counts, indirect_args, sizeof(input.workgroup_counts));
	}
	uint64_t size = sizeof(uint32_t);
	if (std::ranges::find(input.workgroup_counts, 0u) == std::end(input.workgroup_counts)) {
		size = uint64_t {input.lds_size_dwords} * sizeof(uint32_t);
		EXIT_IF(size == 0 || size > limit);
		for (const auto count: input.workgroup_counts) {
			EXIT_IF(size > limit / count);
			size *= count;
		}
	}
	bindings.shared_memory = {storage.Handle(), 0, size};
}

// Names the game pass (debug marker) of a skipped compute dispatch, once per marker.
static void LogSkippedDispatch(const char* kind) {
	static std::mutex               mutex;
	static std::vector<std::string> seen;
	const auto                      marker = DebugMarkerPath();
	std::scoped_lock                lock(mutex);
	if (seen.size() < 64u && std::ranges::find(seen, marker) == seen.end()) {
		seen.push_back(marker);
		std::fprintf(stderr, "CS_SKIPPED %s marker=[%s]\n", kind, marker.c_str());
	}
}

// KYTY_DIAG_BARRIER_EVERY_CMD=1 (diagnostic, slow): a full memory barrier before every draw and
// dispatch, so no GPU command can overlap an earlier one (tests for a missing barrier).
static bool BarrierEveryCmdEnabled() {
	static constinit Common::OnceValue<bool> on_once;
	const bool on = on_once.Get([] {
		const bool enabled = Common::EnvRead::BarrierEveryCmd();
		if (enabled) std::fprintf(stderr, "DIAG_BARRIER_EVERY_CMD enabled\n");
		return enabled;
	});
	return on;
}
static void FullMemoryBarrier(vk::CommandBuffer vk_buffer) {
	vk::MemoryBarrier2 barrier {};
	barrier.srcStageMask  = vk::PipelineStageFlagBits2::eAllCommands;
	barrier.srcAccessMask = vk::AccessFlagBits2::eMemoryWrite;
	barrier.dstStageMask  = vk::PipelineStageFlagBits2::eAllCommands;
	barrier.dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
	vk::DependencyInfo dependency {};
	dependency.memoryBarrierCount = 1;
	dependency.pMemoryBarriers    = &barrier;
	vk_buffer.pipelineBarrier2(dependency);
}

namespace {
// Diagnostics E + Variant B/C bind state epoch and run-local 4 KiB page dedup (Bounded DWB).
std::atomic<uint64_t> g_compute_bind_epoch {1};
thread_local bool     g_in_pure_compute_run = false;
std::atomic<uint32_t> g_dump_seq {0};
std::atomic<bool>     g_dump_last_was_compute {false};
std::atomic<uint32_t> g_dump_frame_seen {UINT32_MAX};

// Variant D: Particle Finalize shader hashes and target DrawIndirect buffer slot.
constexpr uint64_t kPfClear = 0xd96ad85984ac34b8ull; // V#[0]
constexpr uint64_t kPfCull  = 0x525a55d3242304c9ull; // V#[1]
constexpr uint64_t kPfScan  = 0x68beec32ff5a4babull; // V#[0]
constexpr uint64_t kPfScat  = 0x01025cd5c3102c4cull; // V#[1]

struct AddrRange {
	uint64_t start = 0;
	uint64_t end   = 0;
};

[[nodiscard]] bool RangesOverlap(uint64_t a, uint64_t a_size, uint64_t b, uint64_t b_size) noexcept {
	if (a == 0u || a_size == 0u || b == 0u || b_size == 0u) return false;
	const uint64_t a_end = (a + a_size > a) ? (a + a_size) : UINT64_MAX;
	const uint64_t b_end = (b + b_size > b) ? (b + b_size) : UINT64_MAX;
	return a < b_end && b < a_end;
}

[[nodiscard]] bool IsPfHash(uint64_t hash, uint32_t& di_slot_out) noexcept {
	switch (hash) {
		case kPfClear: di_slot_out = 0u; return true;
		case kPfCull:  di_slot_out = 1u; return true;
		case kPfScan:  di_slot_out = 0u; return true;
		case kPfScat:  di_slot_out = 1u; return true;
		default: return false;
	}
}

[[nodiscard]] uint64_t ExtractBufferAddress(const ShaderRecompiler::IR::ResourceSnapshot& snap,
                                            uint32_t resource_index, uint64_t& size_out) noexcept {
	size_out = 0;
	if (resource_index >= snap.buffers.size()) return 0;
	const auto& val = snap.buffers[resource_index];
	if (val.dword_count < 4u) return 0;
	ShaderBufferResource desc {};
	std::memcpy(&desc, val.dwords.data(), sizeof(desc));
	size_out = desc.GetSize();
	return desc.Base48();
}

[[nodiscard]] bool IsPureBufferComputeCached(const ShaderRecompiler::IR::CompiledShaderInfo& program,
                                             bool lds_storage) noexcept {
	struct Entry {
		const ShaderRecompiler::IR::CompiledShaderInfo* ptr  = nullptr;
		bool                                            pure = false;
	};
	thread_local std::array<Entry, 64> cache {};
	thread_local uint32_t              next_slot = 0;
	if (lds_storage) return false;
	for (const auto& e: cache) {
		if (e.ptr == &program) return e.pure;
	}
	bool pure = program.info.images.empty() && !program.info.uses_image_heap && !program.info.uses_gds &&
	            !program.has_address_writes &&
	            program.bindings.descriptor_counts[static_cast<size_t>(
	                ShaderRecompiler::IR::DescriptorBindingKind::SharedMemory)] == 0u &&
	            program.bindings.descriptor_counts[static_cast<size_t>(
	                ShaderRecompiler::IR::DescriptorBindingKind::Gds)] == 0u &&
	            program.shader_hash != 0x2bd3cd129405f9a9ull;
	if (pure) {
		for (const auto& b: program.info.buffers) {
			if (b.append_counter != ShaderRecompiler::IR::BufferResource::NoAppendCounter) {
				pure = false;
				break;
			}
		}
	}
	cache[next_slot] = Entry {&program, pure};
	next_slot        = (next_slot + 1u) % static_cast<uint32_t>(cache.size());
	return pure;
}

[[nodiscard]] uint32_t CountWrittenPages4k(const PreparedBindings& prepared,
                                          const ShaderRecompiler::IR::CompiledShaderInfo& program) noexcept {
	std::array<uint64_t, 64> pages {};
	uint32_t                 count = 0;
	for (const auto& b: program.info.buffers) {
		if (!b.written || b.descriptor_index == UINT32_MAX || b.descriptor_index >= prepared.buffer_sources.size()) {
			continue;
		}
		const auto& src = prepared.buffer_sources[b.descriptor_index];
		if (src.address == 0u || src.size == 0u) continue;
		const uint64_t lo = src.address & ~uint64_t {0xfffu};
		const uint64_t hi = (src.address + src.size - 1u) & ~uint64_t {0xfffu};
		for (uint64_t p = lo; p <= hi; p += 0x1000u) {
			bool seen = false;
			for (uint32_t i = 0; i < count; ++i) {
				if (pages[i] == p) {
					seen = true;
					break;
				}
			}
			if (!seen) {
				if (count < pages.size()) {
					pages[count++] = p;
				} else {
					return count + 1u;
				}
			}
		}
	}
	return count;
}

void DumpComputeRunRow(const ShaderRecompiler::IR::CompiledShaderInfo& program,
                       const PreparedBindings& prepared, uint32_t gx, uint32_t gy, uint32_t gz,
                       uint32_t mode, bool pure, bool indirect) noexcept {
	const uint32_t df = Common::ComputeOpt::DumpFrame();
	if (df == 0u) return;
	const uint32_t frame = DebugPresentCount().load(std::memory_order_relaxed);
	if (frame != df) return;
	if (g_dump_frame_seen.load(std::memory_order_relaxed) != df) {
		g_dump_frame_seen.store(df, std::memory_order_relaxed);
		g_dump_seq.store(0u, std::memory_order_relaxed);
	}
	uint32_t n_written = 0;
	for (const auto& b: program.info.buffers) {
		if (b.written) ++n_written;
	}
	const uint32_t seq     = g_dump_seq.fetch_add(1u, std::memory_order_relaxed);
	const uint32_t w_pages = CountWrittenPages4k(prepared, program);
	const size_t   n_srt   = prepared.runtime != nullptr && prepared.runtime->resources != nullptr
	                             ? prepared.runtime->resources->flattened_srt.size()
	                             : 0u;
	g_dump_last_was_compute.store(true, std::memory_order_relaxed);
	std::fprintf(stderr,
	             "COMPUTE_RUN_ROW seq=%u hash=%016llx gx=%u gy=%u gz=%u mode=%x pure=%u ind=%u n_buf=%zu n_w=%u n_img=%zu n_srt=%zu w_pages=%u\n",
	             seq, static_cast<unsigned long long>(program.shader_hash), gx, gy, gz, mode,
	             pure ? 1u : 0u, indirect ? 1u : 0u, program.info.buffers.size(), n_written,
	             program.info.images.size(), n_srt, w_pages);
}
} // namespace

void NotifyComputeBindStateBroken() noexcept {
	g_compute_bind_epoch.fetch_add(1u, std::memory_order_relaxed);
}

// Variant C (KYTY_PERF_COMPUTE_RUN=1): run-local O(1) 4 KiB page dedup for TextureCache::InvalidateMemoryFromGPU.
// Returns true if at least one 4 KiB page in [address, address + size) has not yet been invalidated in this run.
bool RunPageDedupShouldInvalidate(uint64_t address, uint64_t size) noexcept {
	if (!g_in_pure_compute_run || address == 0u || size == 0u) return true;
	struct Slot {
		uint64_t epoch = 0;
		uint64_t page  = 0;
	};
	constexpr uint32_t           kSlots = 256u;
	constexpr uint32_t           kMask  = kSlots - 1u;
	thread_local std::array<Slot, kSlots> table {};
	const uint64_t epoch = g_compute_bind_epoch.load(std::memory_order_relaxed);
	const uint64_t lo    = address >> 12u;
	const uint64_t hi    = (address + size - 1u) >> 12u;
	if (hi - lo >= 16u) return true;
	bool need = false;
	for (uint64_t p = lo; p <= hi; ++p) {
		uint32_t idx = static_cast<uint32_t>((p * 0x9E3779B97F4A7C15ull) >> 56u) & kMask;
		bool     found = false;
		uint32_t empty = kSlots;
		for (uint32_t probe = 0; probe < 8u; ++probe) {
			const uint32_t i = (idx + probe) & kMask;
			if (table[i].epoch == epoch && table[i].page == p) {
				found = true;
				break;
			}
			if (table[i].epoch != epoch && empty == kSlots) {
				empty = i;
			}
		}
		if (!found) {
			need = true;
			const uint32_t dst = (empty < kSlots) ? empty : idx;
			table[dst]         = Slot {epoch, p};
		}
	}
	return need;
}

void NoteComputeRunBreak(const char* kind) noexcept {
	BufferCache::InvalidateComputeWriteCache();
	if (g_dump_last_was_compute.exchange(false, std::memory_order_relaxed)) {
		const uint32_t seq = g_dump_seq.load(std::memory_order_relaxed);
		std::fprintf(stderr, "COMPUTE_RUN_BREAK kind=%s seq=%u\n", kind, seq);
	}
}

struct PendingPfEntry {
	uint64_t                                   shader_hash   = 0;
	uint64_t                                   di_addr       = 0;
	uint64_t                                   di_size       = 0;
	uint64_t                                   submit_id     = 0;
	uint32_t                                   gx            = 0;
	uint32_t                                   gy            = 0;
	uint32_t                                   gz            = 0;
	uint32_t                                   mode          = 0;
	bool                                       async_compute = false;
	ShaderProgram                              compute_program {};
	ShaderComputeInputInfo                     input_info {};
	ShaderRecompiler::IR::ResourceSnapshot     snapshot {};
	ShaderRecompiler::IR::ResourceSpecialization specialization {};
	bool                                       has_specialization = false;
	std::vector<AddrRange>                     written_ranges;
};

struct RenderExecutor::PendingPfState {
	std::vector<PendingPfEntry> entries;
	// Dry-run / live telemetry per presented frame.
	uint32_t frame         = UINT32_MAX;
	uint32_t total         = 0;
	uint32_t dead          = 0;
	uint32_t live_draw     = 0;
	uint32_t flush_submit  = 0;
	uint32_t flush_compute = 0;
	uint32_t flush_readmem = 0;
	uint32_t flush_other   = 0;

	void RollFrame(uint32_t now, int mode) noexcept {
		if (frame == now) return;
		if (frame != UINT32_MAX && total != 0u) {
			std::fprintf(stderr,
			             "DEAD_PF_STATS mode=%d frame=%u total=%u dead=%u live_draw=%u flush_submit=%u flush_compute=%u flush_readmem=%u flush_other=%u\n",
			             mode, frame, total, dead, live_draw, flush_submit, flush_compute, flush_readmem, flush_other);
		}
		frame         = now;
		total         = 0;
		dead          = 0;
		live_draw     = 0;
		flush_submit  = 0;
		flush_compute = 0;
		flush_readmem = 0;
		flush_other   = 0;
	}
};

void RenderExecutor::EnsurePfHooksInstalled() {
	if (m_pf_hooks_installed) return;
	m_pf_hooks_installed = true;
	m_pending_pf_state   = {new PendingPfState {}, [](PendingPfState* s) { delete s; }};
	m_context.GetCommandScheduler().SetPfHardFlushHook([this] {
		if (!m_flushing_pf) FlushAllPendingPf("submit");
	});
	BufferCache::SetPfFlushHook(this, [](void* user, uint64_t vaddr, uint64_t size) {
		auto* self = static_cast<RenderExecutor*>(user);
		if (self != nullptr && !self->m_flushing_pf) {
			self->FlushPendingPfForRange(vaddr, size, "readmem");
		}
	});
}

void RenderExecutor::ExecuteDeferredPfEntry(PendingPfEntry& entry, CommandBuffer& buffer) {
	// Rebind pointers to entry's owned snapshot & specialization.
	entry.input_info.stage.resources      = &entry.snapshot;
	entry.input_info.stage.specialization = entry.has_specialization ? &entry.specialization : nullptr;
	entry.input_info.stage.stagef_record  = nullptr;

	Common::VramAnomaly::CommandScope diag_command("Deferred",0,entry.compute_program.id);
    if (diag_command.active) Common::VramAnomaly::CurrentContext().frame=DebugPresentCount().load();
	auto& pipeline = m_context.GetPipelineCache().GetComputePipeline(entry.input_info, entry.compute_program);
	PreparedBindings  bindings {};
	PreparedBindings* descriptor_stage = &bindings;
	PrepareBindings(entry.input_info.stage, bindings);
	FindBuffers(std::span {&descriptor_stage, 1u});
	RebindBuffers(bindings);
	auto vk_buffer = buffer.Handle();
	CommitBindings(buffer, vk::PipelineBindPoint::eCompute, pipeline,
	               std::span {&descriptor_stage, 1u});
	const bool after_dispatch = ComputeAccessPending() && ComputeHazardCovered() &&
	                            bindings.shared_memory.buffer == nullptr;
	if (!after_dispatch) {
		ShaderWriteHazardBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
		NoteComputeHazardBarrier();
	}
	const uint64_t epoch = g_compute_bind_epoch.load(std::memory_order_relaxed);
	const bool     skip_bind = Common::ComputeOpt::ComputeCct() && m_last_op_was_pure_compute &&
	                       m_last_compute_cmdbuf == vk_buffer &&
	                       m_last_compute_pipeline == pipeline.pipeline &&
	                       m_last_compute_epoch == epoch;
	if (!skip_bind) {
		vk_buffer.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline.pipeline);
		m_last_compute_cmdbuf      = vk_buffer;
		m_last_compute_pipeline    = pipeline.pipeline;
		m_last_compute_epoch       = epoch;
		m_last_op_was_pure_compute = Common::ComputeOpt::ComputeCct();
	}
	vk_buffer.dispatch(entry.gx, entry.gy, entry.gz);
	Common::R3Diag::GetCounters().host_dispatches_issued.fetch_add(1, std::memory_order_relaxed);
	Common::DebugCounters::Add(Common::DebugCounters::Counter::Dispatches);
	m_context.GetBufferCache().NoteCommandEmitted();
	SetComputeAccessPending();
}

void RenderExecutor::FlushPendingPfForRange(uint64_t addr, uint64_t size, const char* reason) {
	if (!m_pending_pf_state || m_pending_pf_state->entries.empty() || m_flushing_pf) return;
	auto& st       = *m_pending_pf_state;
	const int mode = Common::ComputeOpt::DeadPfElision();
	st.RollFrame(DebugPresentCount().load(std::memory_order_relaxed), mode);

	bool any_match = false;
	for (const auto& e: st.entries) {
		if (RangesOverlap(addr, size, e.di_addr, e.di_size)) {
			any_match = true;
			break;
		}
		for (const auto& w: e.written_ranges) {
			if (RangesOverlap(addr, size, w.start, w.end - w.start)) {
				any_match = true;
				break;
			}
		}
		if (any_match) break;
	}
	if (!any_match) return;

	// Fail-closed: preserve strict FIFO ordering by flushing all entries up to the latest matching entry,
	// or simply all matching entries (for PF all writes are isolated per system except shared pools; flushing all
	// guarantees strict order against the reader!).
	const uint32_t flushed = static_cast<uint32_t>(st.entries.size());
	if (std::strcmp(reason, "draw_indirect_args") == 0 || std::strcmp(reason, "draw_indirect_count") == 0) {
		st.live_draw += flushed;
	} else if (std::strcmp(reason, "readmem") == 0) {
		st.flush_readmem += flushed;
	} else if (std::strcmp(reason, "compute") == 0) {
		st.flush_compute += flushed;
	} else {
		st.flush_other += flushed;
	}
	std::vector<PendingPfEntry> todo;
	todo.swap(st.entries);
	BufferCache::SetPendingPfCount(0u);
	if (mode == 2) {
		m_flushing_pf = true;
		auto& sched = m_context.GetCommandScheduler();
		if (sched.Active()) {
			auto& cmd = sched.Current();
			cmd.EndRendering();
			for (auto& e: todo) {
				ExecuteDeferredPfEntry(e, cmd);
			}
		}
		m_flushing_pf = false;
	}
}

void RenderExecutor::FlushAllPendingPf(const char* reason) {
	if (!m_pending_pf_state || m_pending_pf_state->entries.empty() || m_flushing_pf) return;
	auto& st       = *m_pending_pf_state;
	const int mode = Common::ComputeOpt::DeadPfElision();
	st.RollFrame(DebugPresentCount().load(std::memory_order_relaxed), mode);
	const uint32_t flushed = static_cast<uint32_t>(st.entries.size());
	if (std::strcmp(reason, "submit") == 0) {
		st.flush_submit += flushed;
	} else if (std::strcmp(reason, "compute") == 0) {
		st.flush_compute += flushed;
	} else if (std::strcmp(reason, "readmem") == 0) {
		st.flush_readmem += flushed;
	} else {
		st.flush_other += flushed;
	}
	std::vector<PendingPfEntry> todo;
	todo.swap(st.entries);
	BufferCache::SetPendingPfCount(0u);
	if (mode == 2) {
		m_flushing_pf = true;
		auto& sched = m_context.GetCommandScheduler();
		if (sched.Active()) {
			auto& cmd = sched.Current();
			cmd.EndRendering();
			for (auto& e: todo) {
				ExecuteDeferredPfEntry(e, cmd);
			}
		}
		m_flushing_pf = false;
	}
}

// До CommitBindings, под блокировкой кэша. Переход к чтению выполнит общий путь.
void TextureCache::WgWetRead(CommandBuffer& command, ImageId id, const ImageDesc& desc) {
    const unsigned mode=WgWet::Mode();
    if (!mode || !id || command.IsInvalid() || desc.type!=BindingType::Texture) return;
    std::scoped_lock lock{m_lock};
    auto* p=m_slot_images.try_get(id);
    if (!p || !p->registered || p->depth_id || p->binding.needs_rebind) return;
    auto& image=*p;
    const auto& info=image.info;
    // Проверяем тот же формат и аспект, что Image::FindView при привязке T#6.
    // В исходном TextureViewInfo аспект ещё eColor даже для выборки глубины.
    const auto v=image.NormalizeView(desc.view_info);
    const auto base=info.data.address;
    const auto meta=info.metadata.range.address;
    const auto frame=DebugPresentCount().load(std::memory_order_relaxed);
    const auto version=image.content_serial;
    const auto it=m_surface_metas.find(meta);
    const bool match=it!=m_surface_metas.end() && it->second.type==MetaDataInfo::Type::HTile;
    const bool shape=match && HtileSliceClearMode()!=0 && it->second.layers==1 &&
        it->second.size==WgWet::meta_size && info.metadata.range.size==WgWet::meta_size &&
        info.metadata.kind==ImageMetadataKind::Htile && info.data.size==WgWet::size &&
        desc.info.data==info.data && info.extent.width==1024 && info.extent.height==1024 &&
        info.extent.depth==1 && info.resources.levels==1 && info.resources.layers==1 &&
        info.samples==1 && !info.HasStencil() && image.backing.image && image.backing.samples==1 &&
        image.backing.layers==1 && image.backing.mip_levels==1 &&
        image.backing.format==vk::Format::eD32Sfloat && v.format==image.backing.format &&
        v.aspect==vk::ImageAspectFlagBits::eDepth && !v.base_layer && !v.base_level &&
        v.layer_count==1 && v.level_count==1 && image.usage.depth_target;
    const bool pending=match && it->second.SliceCleared(0);
    const auto state=match ? it->second.wg_wet : WgWet::State{};
    const auto why=state.Check(mode,base,image.serial,frame,version,shape,pending,
                               image.IsCpuDirty() || image.IsBufferModified());
    const bool capture=GateSeq::active && GateSeq::active->window<1000000 && GateSeq::WetMode()==2;
    if (pending && state.serial && why==WgWet::Shape) {
        static std::atomic_uint failures {};
        if (failures.fetch_add(1,std::memory_order_relaxed)<6) {
            std::fprintf(stderr,"WG_WET_SHAPE owner=%d address=%d range=%d fmt=%d aspect=%d layers=%u levels=%u usage=%d image=%d samples=%u backing_layers=%u backing_levels=%u base_layer=%u base_level=%u\n",
                int(state.owner==image.serial),int(state.base==base),int(desc.info.data==info.data),
                int(v.format==image.backing.format),int(v.aspect==vk::ImageAspectFlagBits::eDepth),
                unsigned(v.layer_count),unsigned(v.level_count),int(image.usage.depth_target),int(bool(image.backing.image)),
                unsigned(image.backing.samples),unsigned(image.backing.layers),unsigned(image.backing.mip_levels),
                unsigned(v.base_layer),unsigned(v.base_level));
        }
    }
    if (capture && (why==WgWet::Apply || why==WgWet::Observe))
        GateSeq::read(command.Handle(),image,WgWet::shader,6,'X');
    if (why==WgWet::Apply) {
        auto& m=it->second;
        m.wg_wet.Consume(why,m,[&] {
            vk::ClearValue value{};
            value.depthStencil=vk::ClearDepthStencilValue{0.0f,0u};
            ClearImage(command,id,image.backing.format,{vk::ImageAspectFlagBits::eDepth,0,1,0,1},value);
        },[&]{ BumpMetaEpoch(); });
    }
    static std::atomic_uint64_t counts[WgWet::Count]{};
    const auto n=1+counts[why].fetch_add(1,std::memory_order_relaxed);
    if (capture || n<=8 || (n&(n-1))==0 || n%512==0) {
        static constexpr const char* names[]={"off","shape","no_clear","unproven","changed","unknown_z","dirty","observe","apply"};
        using U=unsigned long long;
        std::fprintf(stderr,"WG_WET frame=%u mode=%u event=%s n=%llu base=%llx meta=%llx pending=%u zero=%u "
                     "stamp=%u arm=%llu before=%llu after=%llu window=%u ix=%u\n",
                     frame,mode,names[why],U(n),U(base),U(meta),unsigned(pending),unsigned(state.zero),
                     state.stamp,U(state.serial),U(version),U(image.content_serial),
                     capture?GateSeq::active->window:~0u,capture?GateSeq::active->ix:~0u);
    }
}

static void WgWetBefore(RenderContext& ctx,CommandBuffer& cmd,
                        const ShaderRecompiler::IR::CompiledShaderInfo& program,PreparedBindings& bindings) {
    if (program.shader_hash!=WgWet::shader || !WgWet::Mode() ||
        program.info.images.size()<=6 || bindings.images.size()<=6) return;
    const auto& resource=program.info.images[6];
    if (!WgWet::Target(program.shader_hash,6,resource.depth_compare,resource.written)) return;
    const auto& b=bindings.images[6];
    for (size_t i=0;i<bindings.images.size();++i)
        if (i!=6 && bindings.images[i].image_id==b.image_id &&
            bindings.images[i].desc.type==TextureCache::BindingType::Storage) return;
    ctx.GetTextureCache().WgWetRead(cmd,b.image_id,b.desc);
}

// Выборка перед чтением для известных стадий и после записи для экранных вычислительных буферов.
static void SequenceBindings(RenderContext& ctx,vk::CommandBuffer cmd,
                             const ShaderRecompiler::IR::CompiledShaderInfo& program,PreparedBindings& bindings,bool after) {
    auto& a=*GateSeq::active;
    if(!after)++a.dispatch;
    const auto hash=program.shader_hash;
    const bool screen=hash==0x728cb4935198d722ull || hash==0xb90e2024732c6111ull;
    const bool combine=hash==0x3b9d96bf1ea203beull;
    // Состояние до сравнения глубины и записи цвета. Не вызывать поиск текстур из диагностики.
    const auto wet_mode=GateSeq::WetMode();
    if(wet_mode && a.window<1000000){
        const bool wet=hash==0x84f5a0d3f1b8fe6aull;
        const bool fog=hash==0x2b6417d1a9a30084ull;
        const bool light=hash==0xa2a4f71136296227ull;
        const bool prep=hash==0x5e221bbbc179b208ull;
        if(wet || fog || light || prep){
            for(uint32_t i=0;i<program.info.images.size();++i){
                const auto& im=program.info.images[i];
                const bool cmp=(wet||fog) && !after && im.depth_compare;
                const bool albedo=wet && ((i==12 && !after)||i==16);
                const bool shade=(light && after && i==16)||(prep && !after && i==3);
                if(!cmp && !albedo && !shade)continue;
                if(i>=bindings.images.size() || !bindings.images[i].image_id){
                    std::fprintf(stderr,"WET_MISSING w=%u ix=%u dispatch=%u hash=%016llx i=%u\n",
                        a.window,a.ix,a.dispatch,(unsigned long long)hash,i);
                    continue;
                }
                const auto& tex=bindings.images[i];
                auto& img=ctx.GetTextureCache().GetImage(tex.image_id);
                const auto& want=tex.desc.view_info;
                const auto view=tex.mip_views.empty()?tex.image_view:tex.mip_views.front();
                const ImageViewInfo* cached=nullptr;
                for(const auto& item:img.views)if(item.view==view){cached=&item.info;break;}
                const auto n=a.taps.size();
                const char role=cmp?'D':prep?'P':after?'W':i==16?'B':'I';
                // В первом режиме карту глубины только идентифицируем. Читаем цвет после wetness.
                const bool sample=shade || (wet && i==16 && after) ||
                    (wet_mode==2 && wet && (cmp || (i==12 && !after)));
                if(sample && cached && !cached->base_layer && !cached->base_level &&
                   tex.layout!=vk::ImageLayout::eUndefined)
                    GateSeq::read(cmd,img,hash,i,role);
                const auto kind=ShaderRecompiler::IR::DescriptorBindingForImage(im);
                std::fprintf(stderr,
                    "WET_BIND w=%u ix=%u dispatch=%u hash=%016llx i=%u role=%c vk=%u index=%u "
                    "object=%p view=%llx addr=%llx bytes=%llu extent=%ux%u backing=%u requested=%u "
                    "cached=%u aspect=%u base_level=%u base_layer=%u version=%llu mode=%u sample=%u copied=%u\n",
                    a.window,a.ix,a.dispatch,(unsigned long long)hash,i,role,kind?unsigned(*kind):~0u,im.descriptor_index,
                    static_cast<void*>(&img),(unsigned long long)reinterpret_cast<uintptr_t>(static_cast<VkImageView>(view)),
                    (unsigned long long)img.info.data.address,(unsigned long long)img.info.data.size,
                    img.backing.extent.width,img.backing.extent.height,unsigned(img.backing.format),unsigned(want.format),
                    cached?unsigned(cached->format):0u,cached?unsigned(static_cast<VkImageAspectFlags>(cached->aspect)):0u,
                    cached?cached->base_level:~0u,cached?cached->base_layer:~0u,
                    (unsigned long long)img.content_serial,wet_mode,unsigned(sample),unsigned(a.taps.size()>n));
            }
            return;
        }
    }
    if(!screen && !combine)return;
    for(uint32_t i=0;i<bindings.images.size() && i<program.info.images.size();++i){
        auto& b=bindings.images[i];
        if(!b.image_id || b.layout==vk::ImageLayout::eUndefined || b.desc.view_info.base_layer!=0)continue;
        if(screen ? (i!=6 && (after || i!=4)) : (i!=(after?16u:8u)))continue;
        auto& target=ctx.GetTextureCache().GetImage(b.image_id);
        const auto count=a.taps.size();
        GateSeq::read(cmd,target,hash,i,after?'W':'S');
        std::fprintf(stderr,"HDR_BIND window=%u ix=%u dispatch=%u bind=%u after=%d ptr=%p addr=%llx bytes=%llu fmt=%u copied=%d\n",
            a.window,a.ix,a.dispatch,i,int(after),static_cast<void*>(&target),(unsigned long long)target.info.data.address,
            (unsigned long long)target.info.data.size,unsigned(target.backing.format),int(a.taps.size()>count));
    }
}

static void ShadowBindings(RenderContext& ctx,vk::CommandBuffer cmd,
                           const ShaderRecompiler::IR::CompiledShaderInfo& program,PreparedBindings& bindings,bool after) {
    constexpr uint64_t resolve=0xf166de5295d00708ull;
    const auto hash=program.shader_hash;
    const bool prep=hash==0x5e221bbbc179b208ull;
    const bool mask=hash==0x358db4f3f031ca28ull;
    if(!after && (hash==0x728cb4935198d722ull || hash==0xb90e2024732c6111ull))
        GateSeq::sample(ctx.GetGraphics(),DebugPresentCount().load());
    if(hash!=resolve && !mask && !prep)return;
    if(after && hash==resolve && ShadowProbe::active)++ShadowProbe::active->cascades;
    for(uint32_t i=0;i<bindings.images.size() && i<program.info.images.size();++i){
        auto& b=bindings.images[i];
        if(!b.image_id || b.layout==vk::ImageLayout::eUndefined || program.info.images[i].written!=after)continue;
        if(prep && (i!=3 || after))continue;
        if(mask && (i!=3 || !after))continue;
        auto& image=ctx.GetTextureCache().GetImage(b.image_id);
        const uint64_t a=image.info.data.address,n=image.info.data.size;
        if(!after && n && (i==0 || i==5 || prep))ctx.GetTextureCache().WatchAlias(b.image_id);
        ShadowWatch::record(after?"CS_WRITE":"CS_READ",a,n,i,b.desc.view_info.base_layer,hash);
        if(n && a && hash==resolve && (i==0 || i==3 || i==6))
            ShadowWatch::direct(a,n,i,ctx.GetBufferCache().WatchDirectOverlap(a,n));
        if(!ShadowProbe::active || b.desc.view_info.base_layer!=0 || image.backing.extent.width<960)continue;
        auto& g=ctx.GetGraphics();
        if(prep)ShadowProbe::copy(g,cmd,image,"colorIn");
        else if(mask)ShadowProbe::copy(g,cmd,image,"mask");
        else if(i==0 && !after && image.backing.format==vk::Format::eR32Sfloat)
            ShadowProbe::copy(g,cmd,image,"resolveZ");
        else if(i==1 && !after && image.backing.format==vk::Format::eR8Uint)
            ShadowProbe::copy(g,cmd,image,"plane");
        else if(i==3 && !after && image.backing.format==vk::Format::eD32Sfloat &&
                image.backing.extent.width==2048 && ShadowProbe::active->cascades<2)
            ShadowProbe::copy(g,cmd,image,"map"+std::to_string(ShadowProbe::active->cascades+1));
        else if(i==5 && !after)ShadowProbe::copy(g,cmd,image,"prior");
        else if(i==6 && after && ShadowProbe::active->cascades<=4)
            ShadowProbe::copy(g,cmd,image,"cascade"+std::to_string(ShadowProbe::active->cascades));
    }
}

void RenderExecutor::DispatchDirect(uint64_t submit_id, CommandBuffer& buffer,
                                    uint32_t thread_group_x, uint32_t thread_group_y,
                                    uint32_t thread_group_z, uint32_t mode, bool async_compute) {
	const Common::SlowFrame::Scope slow_frame_scope(Common::SlowFrame::DispatchOp); // KYTY_TRACE_SLOW_FRAMES
	CleanDraws::NoteBreak(async_compute ? CleanDraws::BreakAsync : CleanDraws::BreakDispatch); // KYTY_TRACE_CLEAN_DRAWS
	DispatchCensusTimer         census_timer(buffer.GetShaders().GetCs().cs_regs.data_addr, async_compute); // KYTY_TRACE_DISPATCH_CENSUS
	ChunkLead::FloorPhase       floor_phase(ChunkLead::FpD1); // KYTY_TRACE_PEEK_CENSUS (way B W0 D1-D7)
	GpuBurnAt(GpuBurnSite::Dispatch); // KYTY_DIAG_GPU_BURN_AT=dispatch (measurement only)
	// KYTY_DIAG_GPU_BURN_AT=dispatch_async / dispatch_gfx (measurement only): the asynchronous compute queues' dispatches
	// or the graphics queue's (step 0c).
	GpuBurnAt(async_compute ? GpuBurnSite::DispatchAsync : GpuBurnSite::DispatchGfx);
	{
		const DispatchSubTimer p0_timer(DispatchSub::P0Note); // KYTY_TRACE_DISPATCH_CENSUS
		m_context.GetCommandScheduler().NoteGpuCommand();
	}
	KYTY_PROFILER_BLOCK("Dispatch(direct)");
	EXIT_IF(buffer.IsInvalid());
	{
		const DispatchSubTimer p0_timer(DispatchSub::P0Pop); // KYTY_TRACE_DISPATCH_CENSUS
		m_context.GetCommandScheduler().PopPendingOperations();
	}
	auto& ctx    = buffer.GetRegisters();
	auto& sh_ctx = buffer.GetShaders();

	buffer.SetDebugInfo(static_cast<uint32_t>(CommandBufferDebugOp::DispatchDirect), submit_id,
	                    thread_group_x, thread_group_y, thread_group_z, mode,
	                    sh_ctx.GetCs().cs_regs.data_addr);

	if (thread_group_x == 0 || thread_group_y == 0 || thread_group_z == 0) {
		static std::atomic<uint32_t> log_count {0};
		if (log_count.fetch_add(1, std::memory_order_relaxed) < 32) {
			LOGF("GraphicsRenderDispatchDirect: skipping zero-sized dispatch groups=%ux%ux%u "
			     "mode=0x%08" PRIx32 " shader=0x%016" PRIx64 "\n",
			     thread_group_x, thread_group_y, thread_group_z, mode,
			     sh_ctx.GetCs().cs_regs.data_addr);
		}
		return;
	}

	std::optional<Common::LockGuard> lock_holder;
	{
		KYTY_PROFILER_BLOCK("Dispatch::ContextLock");
		const DispatchSubTimer p0_timer(DispatchSub::P0Lock); // KYTY_TRACE_DISPATCH_CENSUS
		lock_holder.emplace(m_context.GetMutex());
	}
	if (sh_ctx.GetCs().cs_regs.data_addr == 0) {
		LOGF("GraphicsRenderDispatchDirect: temporary: ignoring dispatch with null CS shader, "
		     "groups=%ux%ux%u mode=%u\n",
		     thread_group_x, thread_group_y, thread_group_z, mode);
		return;
	}

	if (sh_ctx.GetCs().cs_regs.data_addr == 0) {
		return;
	}
	const bool unsupported = ShaderComputeSkippedAsUnsupported(sh_ctx.GetCs());
	if (unsupported) {
		LogSkippedDispatch("direct");
		return;
	}

	constexpr uint32_t DISPATCH_INITIATOR_USE_THREAD_DIMENSIONS = 1u << 5u;
	constexpr uint32_t DISPATCH_INITIATOR_BASE_BITS             = 0x41u;
	constexpr uint32_t DISPATCH_INITIATOR_MODIFIER_BITS         = 0xa038u;
	constexpr uint32_t DISPATCH_INITIATOR_KNOWN_MASK =
	    DISPATCH_INITIATOR_BASE_BITS | DISPATCH_INITIATOR_MODIFIER_BITS;

	const uint32_t unknown_mode_bits = mode & ~DISPATCH_INITIATOR_KNOWN_MASK;
	if (unknown_mode_bits != 0) {
		static std::atomic<uint32_t> log_count {0};
		if (log_count.fetch_add(1, std::memory_order_relaxed) < 32) {
			LOGF("GraphicsRenderDispatchDirect: unknown dispatch initiator bits "
			     "mode=0x%08" PRIx32 " unknown=0x%08" PRIx32 " shader=0x%016" PRIx64
			     " groups=%ux%ux%u\n",
			     mode, unknown_mode_bits, sh_ctx.GetCs().cs_regs.data_addr, thread_group_x,
			     thread_group_y, thread_group_z);
		}
	}

	const auto& cs_regs = sh_ctx.GetCs();
	const auto& sh_regs = ctx.GetShaderRegisters();

	ShaderComputeInputInfo input_info {};
	input_info.async_compute = async_compute;
	const bool use_thread_dimensions = (mode & DISPATCH_INITIATOR_USE_THREAD_DIMENSIONS) != 0;
	input_info.dispatch_thread_dimensions = use_thread_dimensions;
	input_info.workgroup_counts[0] = thread_group_x;
	input_info.workgroup_counts[1] = thread_group_y;
	input_info.workgroup_counts[2] = thread_group_z;
	if (use_thread_dimensions) {
		const uint32_t group_sizes[] = {cs_regs.cs_regs.num_thread_x, cs_regs.cs_regs.num_thread_y,
		                                cs_regs.cs_regs.num_thread_z};
		for (uint32_t axis = 0; axis < 3u; ++axis) {
			const auto size = std::max(group_sizes[axis], 1u);
			const auto threads = input_info.workgroup_counts[axis];
			input_info.workgroup_counts[axis] = threads / size + (threads % size != 0u);
		}
	}
	census_timer.Mark(1);
	floor_phase.Next(ChunkLead::FpD2);
	ShaderProgram compute_program;
	if (!TakeResolvedDispatch(input_info, compute_program)) {
		compute_program = m_context.GetPipelineCache().GetComputeProgram(cs_regs, sh_regs, input_info);
	}
	census_timer.Mark(2);
	floor_phase.Next(ChunkLead::FpD3);
	// (Upstream also starts its image heap here, ImageHeap::BeginDraw; not in use, RenderContext::ImageHeapEnabled.)
	// KYTY_DIAG_TWIN_DISPATCH: the other program of a selected dispatch, before anything of the dispatch is recorded.
	TwinDispatch::Twin twin;
	if (TwinDispatch::Enabled()) {
		twin = TwinDispatch::LookUp(m_context, cs_regs, sh_regs, input_info.stage.program->shader_hash, input_info);
	}
	if (use_thread_dimensions) {
		input_info.dispatch_threads_num[0]    = thread_group_x;
		input_info.dispatch_threads_num[1]    = thread_group_y;
		input_info.dispatch_threads_num[2]    = thread_group_z;
	}

	const auto& program   = *input_info.stage.program;
    VillageWriter::ImageTag readProbe(program.shader_hash,1);
	const auto& resources = *input_info.stage.resources;
	const int   pf_mode   = Common::ComputeOpt::DeadPfElision();
	if (pf_mode != 0 && !m_flushing_pf) {
		EnsurePfHooksInstalled();
		auto& st = *m_pending_pf_state;
		st.RollFrame(DebugPresentCount().load(std::memory_order_relaxed), pf_mode);
		uint32_t pf_di_slot = 0;
		if (IsPfHash(program.shader_hash, pf_di_slot)) {
			uint64_t       di_size = 0;
			const uint64_t di_addr = ExtractBufferAddress(resources, pf_di_slot, di_size);
			if (di_addr != 0u && di_size != 0u && program.info.images.empty() && !program.info.uses_image_heap &&
			    !program.info.uses_gds && !program.has_address_writes && !program.info.uses_dma &&
			    !input_info.lds_storage &&
			    program.bindings.descriptor_counts[static_cast<size_t>(
			        ShaderRecompiler::IR::DescriptorBindingKind::SharedMemory)] == 0u) {
				// On new Clear (d96a) for di_addr, any earlier un-read PF entries targeting the same di_addr are dead.
				if (program.shader_hash == kPfClear) {
					for (size_t i = 0; i < st.entries.size();) {
						if (st.entries[i].di_addr == di_addr) {
							++st.dead;
							st.entries.erase(st.entries.begin() + static_cast<ptrdiff_t>(i));
						} else {
							++i;
						}
					}
				}
				++st.total;
				PendingPfEntry entry;
				entry.shader_hash   = program.shader_hash;
				entry.di_addr       = di_addr;
				entry.di_size       = di_size;
				entry.submit_id     = submit_id;
				entry.gx            = thread_group_x;
				entry.gy            = thread_group_y;
				entry.gz            = thread_group_z;
				entry.mode          = mode;
				entry.async_compute = async_compute;
				for (uint32_t ri = 0; ri < program.info.buffers.size(); ++ri) {
					if (!program.info.buffers[ri].written) continue;
					uint64_t       ws = 0;
					const uint64_t wa = ExtractBufferAddress(resources, ri, ws);
					if (wa != 0u && ws != 0u) entry.written_ranges.push_back(AddrRange {wa, wa + ws});
				}
				if (pf_mode == 2) {
					entry.compute_program = compute_program;
					entry.input_info      = input_info;
					entry.snapshot        = resources;
					entry.has_specialization = (input_info.stage.specialization != nullptr);
					if (entry.has_specialization) {
						entry.specialization = *input_info.stage.specialization;
					}
					entry.input_info.stage.resources      = &entry.snapshot;
					entry.input_info.stage.specialization = entry.has_specialization ? &entry.specialization : nullptr;
					entry.input_info.stage.stagef_record  = nullptr;
					st.entries.push_back(std::move(entry));
					BufferCache::SetPendingPfCount(static_cast<uint32_t>(st.entries.size()));
					return;
				} else {
					st.entries.push_back(std::move(entry));
					BufferCache::SetPendingPfCount(static_cast<uint32_t>(st.entries.size()));
				}
			} else if (!st.entries.empty()) {
				FlushAllPendingPf("compute");
			}
		} else if (!st.entries.empty()) {
			if (program.info.uses_dma || program.has_address_writes) {
				FlushAllPendingPf("compute");
			} else {
				for (uint32_t ri = 0; ri < program.info.buffers.size() && !st.entries.empty(); ++ri) {
					uint64_t       rs = 0;
					const uint64_t ra = ExtractBufferAddress(resources, ri, rs);
					if (ra != 0u && rs != 0u) {
						FlushPendingPfForRange(ra, rs, "compute");
					}
				}
			}
		}
	}
	static const bool ref_capture_env = std::getenv("KYTY_TRACE_REF_CAPTURE") != nullptr;
	const bool pure_buf = IsPureBufferComputeCached(program, input_info.lds_storage) &&
	                      !TwinDispatch::Enabled() && !ref_capture_env &&
	                      !Config::GraphicsDebugDumpEnabled() && !DebugRtCollecting() &&
	                      !DebugCaptureFrame().load(std::memory_order_relaxed) &&
	                      !ComputeTrace::ProxyPhaseOn() && !ComputeTrace::ProxyCountsOn() &&
	                      !ComputeTrace::GuestWatchOn() && !ComputeTrace::ObjCensusOn() &&
	                      !ComputeTrace::GuestPokeOn() && !DebugStencilWindow();
	const bool cct_pure = Common::ComputeOpt::ComputeCct() && pure_buf;
	const bool run_pure = Common::ComputeOpt::ComputeRun() && pure_buf;
	const bool dwb_pure = Common::ComputeOpt::ComputeDwb() && pure_buf;
	const bool keep_run = cct_pure || run_pure;
	if (!cct_pure && ComputeTrace::ProxyPhaseOn()) ComputeTrace::ProxyPhaseNote(program.shader_hash, &resources);
	if (DispatchCensusTimer::Enabled()) census_timer.NoteDispatch(input_info, mode); // KYTY_TRACE_DISPATCH_CENSUS
	RecordHtileRewriteClear(m_context.GetTextureCache(), input_info);
	// upstream 01ce9738: metadata addresses can be reused as ordinary buffers, so a metadata write only records the
	// clear state and the dispatch still runs (the guest's stores are kept).
	if (resources.specialization_reads.empty()) {
		UpdateComputeMetaClears(input_info, buffer);
		if ((!cct_pure || resources.uniform_fill.kind != ShaderRecompiler::IR::UniformFillKind::None) &&
		    TryConsumeComputeImageClear(input_info, buffer, thread_group_x, thread_group_y, thread_group_z, mode)) {
			ResetBindings();
			return;
		}
	}

	if (use_thread_dimensions) {
		const uint32_t old_x = thread_group_x;
		const uint32_t old_y = thread_group_y;
		const uint32_t old_z = thread_group_z;
		thread_group_x       = input_info.workgroup_counts[0];
		thread_group_y       = input_info.workgroup_counts[1];
		thread_group_z       = input_info.workgroup_counts[2];

		static std::atomic<uint32_t> log_count {0};
		if (log_count.fetch_add(1, std::memory_order_relaxed) < 32) {
			LOGF("GraphicsRenderDispatchDirect: use-thread-dimensions %ux%ux%u / %ux%ux%u -> "
			     "groups %ux%ux%u\n",
			     old_x, old_y, old_z, std::max(cs_regs.cs_regs.num_thread_x, 1u),
			     std::max(cs_regs.cs_regs.num_thread_y, 1u),
			     std::max(cs_regs.cs_regs.num_thread_z, 1u), thread_group_x, thread_group_y,
			     thread_group_z);
		}
	}

	// KYTY_TRACE_REF_CAPTURE: inputs of one dispatch for the offline reference interpreter. Claimed and its guest
	// memory read before anything of the dispatch is recorded (see RefCapture::Prefetch).
	const bool ref_capture = RefCapture::Claim(program.shader_hash);
	if (ref_capture) RefCapture::Prefetch(cs_regs);
	buffer.EndRendering();
	if (Dlss::ShouldSkipComputeBeforeBindings(program.shader_hash)) {
		SetComputeAccessPending();
		return;
	}
	census_timer.Mark(3);
	floor_phase.Next(ChunkLead::FpD4);
	std::optional<DispatchSubTimer> sub_timer(std::in_place, DispatchSub::Pipeline); // KYTY_TRACE_DISPATCH_CENSUS
	Common::VramAnomaly::CommandScope diag_command("Dispatch",submit_id,compute_program.id);
    if (diag_command.active) Common::VramAnomaly::CurrentContext().frame=DebugPresentCount().load();
	auto& pipeline = m_context.GetPipelineCache().GetComputePipeline(input_info, compute_program);
	auto& bindings = m_compute_bindings;
	PreparedBindings* descriptor_stage = &bindings;
	// KYTY_CHECK_CHUNKS=2 (project 15, the oracle v2): a chunk-member dispatch is prepared once more before its preparation;
	// the two preparations' prints must be equal (renderDraw.cpp ChunkCheckFirst; the commit uses the second).
	const bool chunk_check = ChunkCensus::CheckOn() && ChunkCensus::t_member;
	for (uint32_t preparation = chunk_check ? 0u : 1u; preparation < 2u; preparation++) {
		// The first preparation (the oracle's) into bindings of its own.
		auto&             prepared       = preparation == 0u ? ChunkScratchBindings(4) : bindings;
		PreparedBindings* prepared_stage = &prepared;
		sub_timer.emplace(DispatchSub::PrepareBindings);
		PrepareBindings(input_info.stage, prepared);
		sub_timer.reset();
		if (program.bindings.dispatch_thread_dword != ShaderRecompiler::IR::PushData::NoStart) {
			std::copy(std::begin(input_info.dispatch_threads_num), std::end(input_info.dispatch_threads_num),
			          prepared.shader_data.begin() + program.bindings.dispatch_thread_dword);
		}
		census_timer.Mark(4);
		floor_phase.Next(ChunkLead::FpD5);
		sub_timer.emplace(DispatchSub::FindBuffers);
		FindBuffers(std::span {&prepared_stage, 1u});
		sub_timer.emplace(DispatchSub::PrepareBda);
		if (program.info.uses_dma) {
			m_context.PrepareBda();
		}
		sub_timer.emplace(DispatchSub::RebindImages);
		if (!cct_pure) {
			if (program.info.uses_image_heap) {
				m_context.GetImageHeap().Rebind(*this);
			}
			RebindImages(prepared);
		}
		sub_timer.emplace(DispatchSub::SharedMemory);
		if (!cct_pure) {
			BindSharedMemory(m_context, input_info, prepared);
		}
		sub_timer.emplace(DispatchSub::RebindBuffers);
		{
			struct RunDedupGuard {
				bool prev;
				bool dwb_on;
				explicit RunDedupGuard(bool on, bool dwb) noexcept: prev(g_in_pure_compute_run), dwb_on(dwb) {
					g_in_pure_compute_run = on;
					if (dwb_on) BufferCache::SetComputeDwbActive(true);
				}
				~RunDedupGuard() noexcept {
					if (dwb_on) BufferCache::SetComputeDwbActive(false);
					g_in_pure_compute_run = prev;
				}
			} run_guard(run_pure, dwb_pure);
			RebindBuffers(prepared);
		}
		sub_timer.reset();
		if (preparation == 0u) ChunkCheckFirst(std::span {&prepared_stage, 1u}, nullptr);
	}
	if (chunk_check) ChunkCheckSecond(std::span {&descriptor_stage, 1u}, nullptr, true);
	if (Common::ComputeOpt::DumpFrame() != 0u) {
		DumpComputeRunRow(program, bindings, thread_group_x, thread_group_y, thread_group_z, mode,
		                  IsPureBufferComputeCached(program, input_info.lds_storage), false);
	}
	census_timer.Mark(5);
	floor_phase.Next(ChunkLead::FpD6);

	auto              vk_buffer        = buffer.Handle();
	WgWetBefore(m_context,buffer,program,bindings);
	sub_timer.emplace(DispatchSub::CommitBindings);
	CommitBindings(buffer, vk::PipelineBindPoint::eCompute, pipeline,
	               std::span {&descriptor_stage, 1u});
	sub_timer.reset();
	bool has_storage_writes = bindings.shared_memory.buffer != nullptr ||
	    HasShaderBufferWrites(input_info.stage);
	has_storage_writes =
	    std::any_of(program.info.images.begin(), program.info.images.end(),
	                [](const auto& image) {
		                return image.written && image.resource_class == ShaderRecompiler::IR::ImageResourceClass::Storage;
	                }) ||
	    has_storage_writes;
	has_storage_writes = has_storage_writes ||
	    // Compute shaders that write through device addresses or DMA count as writers, so a writer cannot overlap earlier
	    // readers of the same memory (guest fences are global GPU barriers for the same reason, RELEASE_MEM, WaitRegMem).
	    program.has_address_writes || program.info.uses_dma;
	// A dispatch right after a dispatch relies on the guest's sync,
	// except for the emulator's own shared LDS buffer (one buffer for every dispatch, invisible to
	// the guest) and when no hazard barrier followed the last draw (its reads before our writes).
	const bool after_dispatch = ComputeAccessPending() && ComputeHazardCovered() &&
	                            bindings.shared_memory.buffer == nullptr;

	if (has_storage_writes && !after_dispatch) {
		// A host fence used to serialize every dispatch. Preserve its read-before-write ordering
		// while allowing the queue to execute asynchronously.
		ShaderWriteHazardBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
		NoteComputeHazardBarrier();
	}
	if (StreamlineDlss::Active()) [[unlikely]] {
		const uint64_t sh = program.shader_hash;
		// NEVER touch Postprocessing>FSR3 prepass mask (0x7564766c31f39455, read by Bloom)
		// or generic clear (0x2bd3cd129405f9a9).
		if (!StreamlineDlss::Core::IsProtectedNonSkipHash(sh) &&
		    (sh == StreamlineDlss::Core::kHashFsr3PrepareInputs ||
		     (sh == StreamlineDlss::Core::kHashFsr3Accumulate && StreamlineDlss::SrActive()))) {
			auto make_sl_att = [&](const TextureBinding& tb) -> StreamlineDlss::SceneAttachment {
				StreamlineDlss::SceneAttachment a {};
				if (!tb.image_id || tb.image_view == nullptr) return a;
				const auto& img = m_context.GetTextureCache().GetImage(tb.image_id);
				a.image  = img.backing.image;
				a.view   = tb.image_view;
				// Как в Image::FindView. Гостевой R32 может ссылаться на плоскость глубины D32S8.
				// От реального формата зависят и аспект копии, и барьеры Streamline.
				a.format = IsSupportedSampledDepthFormat(img.backing.format, tb.desc.view_info.format)
				               ? img.NormalizeView(tb.desc.view_info).format : tb.desc.view_info.format;
				a.layout = tb.layout;
				a.usage  = img.backing.usage;
				a.width  = img.info.extent.width;
				a.height = img.info.extent.height;
				return a;
			};
			auto read_fsr3_cb = [&](StreamlineDlss::Fsr3Constants& out_cb) -> bool {
				if (bindings.buffer_sources.empty()) return false;
				const auto&    bs         = bindings.buffer_sources[0];
				const uint32_t byte_off   = bindings.shader_data.empty() ? 0u : (bindings.shader_data[0] & 0xFFu);
				if (bs.address == 0 || bs.size < static_cast<uint64_t>(byte_off) + Dlss::kFsr3ConstantsSizeBytes) {
					return false;
				}
				const uint64_t addr      = bs.address + byte_off;
				auto&          buf_cache = m_context.GetBufferCache();
				std::array<uint8_t, Dlss::kFsr3ConstantsSizeBytes> raw_bytes {};
				bool got = false;
				if (!buf_cache.IsRegionGpuModified(addr, Dlss::kFsr3ConstantsSizeBytes)) {
					std::memcpy(raw_bytes.data(), reinterpret_cast<const void*>(addr), Dlss::kFsr3ConstantsSizeBytes);
					got = true;
				} else if (bs.id) {
					Buffer& host = buf_cache.GetBuffer(bs.id);
					if (host.IsDirect()) {
						std::memcpy(raw_bytes.data(), reinterpret_cast<const void*>(addr), Dlss::kFsr3ConstantsSizeBytes);
						got = true;
					} else {
						const auto mapped = host.Mapped();
						if (!mapped.empty() && addr >= host.CpuAddress()) {
							const uint64_t rel = addr - host.CpuAddress();
							if (rel + Dlss::kFsr3ConstantsSizeBytes <= mapped.size()) {
								std::memcpy(raw_bytes.data(), mapped.data() + rel, Dlss::kFsr3ConstantsSizeBytes);
								got = true;
							}
						}
					}
				}
				if (!got) return false;
				const auto parsed = Dlss::ParseFsr3Constants(raw_bytes);
				if (!parsed.ok) return false;
				const auto& c = parsed.raw;
				out_cb.render_w              = static_cast<uint32_t>(c.renderWidth);
				out_cb.render_h              = static_cast<uint32_t>(c.renderHeight);
				out_cb.upscale_w             = static_cast<uint32_t>(c.upscaleWidth);
				out_cb.upscale_h             = static_cast<uint32_t>(c.upscaleHeight);
				for (int k = 0; k < 4; ++k) out_cb.device_to_view_depth[k] = c.deviceToViewDepth[k];
				out_cb.jitter[0]             = c.jitterOffsetX;
				out_cb.jitter[1]             = c.jitterOffsetY;
				out_cb.mvec_scale[0]         = c.motionVectorScaleX;
				out_cb.mvec_scale[1]         = c.motionVectorScaleY;
				out_cb.mvec_jitter_cancel[0] = c.mvJitterCancellationX;
				out_cb.mvec_jitter_cancel[1] = c.mvJitterCancellationY;
				out_cb.tan_half_fov          = c.tanHalfFov;
				out_cb.frame_index           = c.frameIndex;
				out_cb.delta_time            = c.deltaTimeSec;
				out_cb.valid                 = true;
				return true;
			};

			if (sh == StreamlineDlss::Core::kHashFsr3PrepareInputs && bindings.images.size() >= 4u) {
				StreamlineDlss::Fsr3Constants sl_cb {};
				(void)read_fsr3_cb(sl_cb);
				const auto depth_att = make_sl_att(bindings.images[0]);
				const auto mvec_att  = make_sl_att(bindings.images[1]);
				const auto color_att = make_sl_att(bindings.images[3]);
				StreamlineDlss::NoteFsr3PrepareInputs(vk_buffer, depth_att, mvec_att, color_att, sl_cb);
				// Restore compute bindings/pipeline after SnapshotPairToPrivate barriers before running stock FSR3-PREPARE-INPUTS.
				RebindImages(bindings);
				CommitBindings(buffer, vk::PipelineBindPoint::eCompute, pipeline,
				               std::span {&descriptor_stage, 1u});
				ShaderWriteHazardBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
				NoteComputeHazardBarrier();
			} else if (sh == StreamlineDlss::Core::kHashFsr3Accumulate &&
			           StreamlineDlss::SrActive() && bindings.images.size() > 9u) {
				StreamlineDlss::Fsr3Constants sl_cb {};
				const bool has_cb = read_fsr3_cb(sl_cb);
				const auto out_att = make_sl_att(bindings.images[9]);
				const auto col_att = make_sl_att(bindings.images[3]);
				const StreamlineDlss::SceneAttachment exp_att {};
				if (StreamlineDlss::TryEvaluateDlssSr(vk_buffer, out_att, col_att, exp_att,
				                                      has_cb ? &sl_cb : nullptr)) {
					auto& out_img               = m_context.GetTextureCache().GetImage(bindings.images[9].image_id);
					out_img.MarkGpuModified();
					out_img.shader_write_serial = out_img.content_serial;
					SetComputeAccessPending();
					ResetBindings();
					return;
				}
			}
		}
	} else if (const auto dlss_outcome =
	               Dlss::TryHandleComputeDispatch(m_context, buffer, vk_buffer, program.shader_hash, bindings);
	           dlss_outcome == Dlss::DispatchOutcome::Handled) {
		SetComputeAccessPending();
		ResetBindings();
		return;
	} else if (dlss_outcome == Dlss::DispatchOutcome::FallbackRestoreNeeded) {
		// DLFAIL (ASTRA-63): NGX Evaluate failed after layout transitions / external Vulkan calls.
		// Restore all FSR3 image layouts, compute descriptor bindings, and hazard barrier before running stock FSR3.
		RebindImages(bindings);
		CommitBindings(buffer, vk::PipelineBindPoint::eCompute, pipeline,
		               std::span {&descriptor_stage, 1u});
		ShaderWriteHazardBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
		NoteComputeHazardBarrier();
	}
	census_timer.Mark(6);
	floor_phase.Next(ChunkLead::FpD7);
	sub_timer.emplace(DispatchSub::TailPre); // KYTY_TRACE_DISPATCH_CENSUS: to the recording
	bool writes_flip = false;
	for (uint32_t i = 0; i < program.info.images.size(); i++) {
		if (!program.info.images[i].written) continue;
		const auto r = DecodeNativeDescriptor<ShaderTextureResource>(resources.images[i]);
		if (GpuCheckpoints::IsFlipAddress(r.Base40())) {
			std::vector<GpuCheckpoints::ChainRead> reads;
			for (uint32_t j = 0; j < program.info.images.size(); j++) {
				if (program.info.images[j].written) continue;
				const auto in = DecodeNativeDescriptor<ShaderTextureResource>(resources.images[j]);
				reads.push_back({in.Base40(), static_cast<uint32_t>(in.Format()),
				                 static_cast<uint32_t>(in.Width5()) + 1u, static_cast<uint32_t>(in.Height5()) + 1u,
				                 static_cast<uint32_t>(in.TileMode())});
			}
			GpuCheckpoints::TraceFlipWriter("cs", program.shader_hash, r.Base40(), reads);
			writes_flip = true;
		}
	}
	if (DebugRtCollecting()) ComputeTrace::NoteRtDispatch(program, resources);
	if (Config::GraphicsDebugDumpEnabled() || writes_flip) {
		ComputeTrace::LogDispatch(m_context, cs_regs.cs_regs.data_addr, input_info, thread_group_x, thread_group_y, thread_group_z, mode);
	}

	if (const auto writer_addr = ComputeTrace::CsWriterAddr(); writer_addr != 0) {
		ComputeTrace::CsWriterTrace(writer_addr, program, resources, thread_group_x, thread_group_y, thread_group_z);
	}
	// KYTY_WORKAROUND_DCC_FAST_CLEAR=1: a generic fill shader listed in KYTY_WORKAROUND_FILL_CS_HASHES (default:
	// Ghost of Yotei's 2bd3cd129405f9a9; V# in s[0:3], record s[4:7], one 16-byte record per thread)
	// whose record repeats one byte wrote that key over the range; Ghost of Yotei fast-clears DCC
	// surfaces this way. The fill still runs.
	// KYTY_FIX_DCC_KEY_0X10=1: the same code with a record stride of 256 is the AGC Toolkit's clear to pixel
	// (Agc::Toolkit::cs_dcc_cleartopixel_c): after the Toolkit filled a color target's DCC keys with 0x10 (a clear
	// color none of the fixed codes stands for: Ghost of Yotei clears its motion vectors to NaN), it stores the
	// packed color (1-4 dwords, one per channel of the V#'s 32-bit format) once at the start of every 256-byte block,
	// and the block reads as that element. The store is registered (TextureCache::RegisterDccPixelFill), the
	// texture cache clears the surface to the element at its next use, and the store still runs as written.
	bool dcc_pixel_fill = false;
	if ((TextureCache::DccFastClearEnabled() || TextureCache::DccKey10FixEnabled()) && resources.user_data.size() >= 8u) {
		static const std::string fill_hashes = [] {
			const char* value = std::getenv("KYTY_WORKAROUND_FILL_CS_HASHES");
			return value != nullptr ? std::string(value) : std::string("2bd3cd129405f9a9");
		}();
		// The list's 16-digit hashes compared as numbers (the same matches as a text search for a list of such hashes),
		// without formatting this dispatch's hash.
		static const std::vector<uint64_t> fill_numeric = [] {
			std::vector<uint64_t> ids;
			for (size_t i = 0; i + 16u <= fill_hashes.size();) {
				size_t digits = 0;
				while (digits < 16u && std::isxdigit(static_cast<unsigned char>(fill_hashes[i + digits])) != 0) digits++;
				if (digits == 16u && (i + 16u == fill_hashes.size() ||
				                      std::isxdigit(static_cast<unsigned char>(fill_hashes[i + 16u])) == 0)) {
					ids.push_back(std::strtoull(fill_hashes.substr(i, 16u).c_str(), nullptr, 16));
					i += 16u;
				} else {
					i += digits == 0 ? 1u : digits;
				}
			}
			return ids;
		}();
		if (std::find(fill_numeric.begin(), fill_numeric.end(), program.shader_hash) != fill_numeric.end()) {
			ShaderBufferResource v {};
			std::copy_n(resources.user_data.begin(), 4, v.fields);
			const uint32_t value   = resources.user_data[4];
			const bool     same    = resources.user_data[5] == value && resources.user_data[6] == value &&
			                         resources.user_data[7] == value;
			const uint64_t threads = uint64_t {thread_group_x} * thread_group_y * thread_group_z * 64u;
			const uint64_t bytes   = std::min<uint64_t>(v.GetSize(), threads * 16u);
			if (TextureCache::DccFastClearEnabled() && v.Base48() != 0 && v.Stride() == 16u && !v.SwizzleEnabled() &&
			    !v.AddTid() && bytes != 0) {
				const auto key = static_cast<uint8_t>(value & 0xffu);
                if(v.Base48()==0x5062d80000ull)
                    std::fprintf(stderr,"HDR_DISPATCH frame=%u bytes=%llu uniform=%d word=%08x hash=%016llx\n",
                        DebugPresentCount().load(),(unsigned long long)bytes,int(same),value,(unsigned long long)program.shader_hash);
				m_context.GetTextureCache().RegisterDccFill(v.Base48(), bytes,
				                                            same && value == key * 0x01010101u ? key : uint8_t {0xff});
				NoteComputeRunBreak("dcc_fill");
			}
			if (TextureCache::DccKey10FixEnabled() && v.Base48() != 0 && v.Stride() == 256u && !v.SwizzleEnabled() &&
			    !v.AddTid()) {
				// GFX10 buffer formats of 1-4 32-bit channels (UINT, SINT, FLOAT each): 20-22 (32), 62-64 (32_32),
				// 72-74 (32_32_32), 75-77 (32_32_32_32).
				const uint32_t format      = v.RawFormat();
				const uint32_t channels    = format >= 20u && format <= 22u   ? 1u
				                             : format >= 62u && format <= 64u ? 2u
				                             : format >= 72u && format <= 74u ? 3u
				                             : format >= 75u && format <= 77u ? 4u
				                                                              : 0u;
				const uint64_t store_bytes = std::min<uint64_t>(v.NumRecords(), threads) * 256u;
				if (channels != 0 && store_bytes != 0) {
					std::array<uint32_t, 4> element {};
					for (uint32_t i = 0; i < channels; i++) element[i] = resources.user_data[4u + i];
					m_context.GetTextureCache().RegisterDccPixelFill(v.Base48(), store_bytes, element, channels * 4u);
					NoteComputeRunBreak("dcc_fill");
					dcc_pixel_fill = true;
				}
			}
		}
	}
	// KYTY_WORKAROUND_FILL_CS_HASHES=<hex,...> (logged APPROXIMATION): a listed generic fill shader
	// (V# in s[0:3], value in s4, one formatted store per thread) whose buffer format is a single
	// 32-bit channel with a record stride above 4 bytes fills the whole record range with s4
	// instead of one dword per record. Ghost of Yotei clears its motion vectors to NaN this way
	// (CS 2bd3, stride 256); one dword per 256 bytes left 98% of them at the old value.
	{
		static constinit Common::OnceObject<std::string> fill_list_once;
		const std::string& fill_list = fill_list_once.Get([] {
			const char* value = std::getenv("KYTY_WORKAROUND_FILL_CS_HASHES");
			std::string text  = value != nullptr ? std::string(value) : std::string();
			if (!text.empty()) std::fprintf(stderr, "WORKAROUND_FILL_CS_HASHES APPROXIMATION enabled (%s)\n", text.c_str());
			return text;
		});
		char hash_text[17] {};
		// The text is read only when the list is not empty.
		if (!fill_list.empty()) {
			std::snprintf(hash_text, sizeof(hash_text), "%016llx", static_cast<unsigned long long>(program.shader_hash));
		}
		// KYTY_FIX_DCC_KEY_0X10 replaces this for the clear to pixel registered above: its store runs as written.
		if (dcc_pixel_fill && !fill_list.empty()) {
			static std::atomic_bool logged {false};
			if (!logged.exchange(true)) {
				std::fprintf(stderr, "FIX_DCC_KEY_0X10: KYTY_WORKAROUND_FILL_CS_HASHES not applied to clear-to-pixel stores\n");
			}
		}
		if (!dcc_pixel_fill && !fill_list.empty() && fill_list.find(hash_text) != std::string::npos &&
		    resources.user_data.size() >= 5u) {
			ShaderBufferResource v {};
			std::copy_n(resources.user_data.begin(), 4, v.fields);
			const auto format = static_cast<uint32_t>(v.RawFormat());
			// GFX10 single-channel 32-bit formats: 20 (32_UINT), 21 (32_SINT), 22 (32_FLOAT).
			if ((format == 20u || format == 21u || format == 22u) && v.Stride() > 4u && v.Base48() != 0 &&
			    !v.SwizzleEnabled() && !v.AddTid()) {
				const uint64_t threads = uint64_t {thread_group_x} * thread_group_y * thread_group_z * 64u;
				const uint64_t records = std::min<uint64_t>(v.NumRecords(), threads);
				const uint64_t bytes   = records * v.Stride();
				static std::atomic_uint logged {0};
				if (logged.fetch_add(1) < 16u)
					std::fprintf(stderr, "WORKAROUND_FILL_CS addr=0x%llx bytes=0x%llx stride=%u value=0x%08x\n",
					             static_cast<unsigned long long>(v.Base48()), static_cast<unsigned long long>(bytes),
					             v.Stride(), resources.user_data[4]);
				if (bytes != 0) {
					m_context.GetBufferCache().FillBuffer(v.Base48(), bytes, resources.user_data[4], false);
					PublishCpuDirtyRange(v.Base48(), bytes); // BDA sync epoch, as DMA_DATA fills
					ResetBindings();
					return;
				}
			}
		}
	}
	if (DebugCaptureFrame().load()) ComputeTrace::CapturePreDirect(m_context, buffer, vk_buffer, program, resources);
	if (ref_capture) {
		RefCapture::Before(m_context, vk_buffer, cs_regs, input_info, program, bindings, resources, thread_group_x,
		                   thread_group_y, thread_group_z);
	}
	if (ShadowWatch::on()) ShadowBindings(m_context,vk_buffer,program,bindings,false);
	if (GateSeq::active) SequenceBindings(m_context,vk_buffer,program,bindings,false);
	if (ComputeTrace::CsImageDumpOn()) ComputeTrace::CsImageDumpTrace(m_context, vk_buffer, program, bindings, input_info.stage.resources);
	// KYTY_TRACE_DISPATCH_WATCH=<hex hash> (diagnostic, 4.11: the 2.002 post-cutscene slowdown): per presented frame, the
	// listed shader's dispatches, their thread groups, and the V# in its user data s[0:3] (largest record count, distinct
	// bases); one DISPATCH_WATCH line when the frame changes.
	{
		static constinit Common::OnceValue<uint64_t> watch_once;
		const uint64_t watch = watch_once.Get([] {
			const char* value = std::getenv("KYTY_TRACE_DISPATCH_WATCH");
			return value != nullptr ? std::strtoull(value, nullptr, 16) : 0ull;
		});
		if (watch != 0 && program.shader_hash == watch) {
			static uint32_t frame = 0, n = 0, max_records = 0, stride = 0, direct = 0, mapped = 0, plain = 0, unbound = 0;
			static uint64_t groups = 0, first = 0, host_size = 0;
			static std::vector<uint64_t> bases;
			const auto now = DebugPresentCount().load();
			if (now != frame && n != 0) {
				std::fprintf(stderr,
				             "DISPATCH_WATCH frame=%u n=%u groups=%llu max_records=%u stride=%u bases=%zu first=0x%llx "
				             "host[direct=%u bar_mapped=%u device=%u none=%u largest=0x%llx]\n",
				             frame, n, static_cast<unsigned long long>(groups), max_records, stride, bases.size(),
				             static_cast<unsigned long long>(first), direct, mapped, plain, unbound,
				             static_cast<unsigned long long>(host_size));
				n = 0, groups = 0, max_records = 0, stride = 0, first = 0, direct = 0, mapped = 0, plain = 0, unbound = 0;
				host_size = 0;
				bases.clear();
			}
			frame = now;
			n++;
			// The host buffer the dispatch's first binding uses: guest memory imported (direct), resizable-BAR mapped, or
			// plain device memory.
			if (!bindings.buffer_sources.empty() && bindings.buffer_sources[0].id) {
				auto& host = m_context.GetBufferCache().GetBuffer(bindings.buffer_sources[0].id);
				if (host.IsDirect()) {
					direct++;
				} else if (!host.Mapped().empty()) {
					mapped++;
				} else {
					plain++;
				}
				host_size = std::max<uint64_t>(host_size, host.Size());
				// Every 100th frame, each dispatch: the range it writes and the host buffer holding it.
				if (now % 100u == 0u && resources.user_data.size() >= 4u) {
					ShaderBufferResource v {};
					std::copy_n(resources.user_data.begin(), 4, v.fields);
					std::fprintf(stderr,
					             "DISPATCH_WATCH_DETAIL frame=%u groups=%u base=0x%llx bytes=0x%llx host=0x%llx+0x%llx %s\n", now,
					             thread_group_x * thread_group_y * thread_group_z, static_cast<unsigned long long>(v.Base48()),
					             static_cast<unsigned long long>(v.GetSize()),
					             static_cast<unsigned long long>(host.CpuAddress()),
					             static_cast<unsigned long long>(host.Size()),
					             host.IsDirect() ? "direct" : !host.Mapped().empty() ? "bar" : "device");
				}
			} else {
				unbound++;
			}
			groups += uint64_t {thread_group_x} * thread_group_y * thread_group_z;
			if (resources.user_data.size() >= 4u) {
				ShaderBufferResource v {};
				std::copy_n(resources.user_data.begin(), 4, v.fields);
				if (v.NumRecords() > max_records) max_records = v.NumRecords(), stride = v.Stride();
				if (first == 0) first = v.Base48();
				if (std::ranges::find(bases, v.Base48()) == bases.end() && bases.size() < 4096u) bases.push_back(v.Base48());
			}
		}
	}
	// KYTY_DIAG_TWIN_DISPATCH: B first, between copies of what the dispatch writes; A below runs on the originals.
	const bool twin_open =
	    twin.program != nullptr &&
	    TwinDispatch::Begin(m_context, vk_buffer, twin, program, pipeline, bindings, resources,
	                        input_info.stage.specialization,
	                        [command = vk_buffer, x = thread_group_x, y = thread_group_y, z = thread_group_z] {
		                        command.dispatch(x, y, z);
	                        });
	sub_timer.emplace(DispatchSub::Record);
	const uint64_t bind_epoch = g_compute_bind_epoch.load(std::memory_order_relaxed);
	const bool     skip_pipe_bind = keep_run && m_last_op_was_pure_compute &&
	                            m_last_compute_cmdbuf == vk_buffer &&
	                            m_last_compute_pipeline == pipeline.pipeline &&
	                            m_last_compute_epoch == bind_epoch;
	if (!skip_pipe_bind) {
		vk_buffer.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline.pipeline);
	}
	if (keep_run) {
		m_last_compute_cmdbuf      = vk_buffer;
		m_last_compute_pipeline    = pipeline.pipeline;
		m_last_compute_epoch       = bind_epoch;
		m_last_op_was_pure_compute = true;
	} else {
		m_last_op_was_pure_compute = false;
		g_compute_bind_epoch.fetch_add(1u, std::memory_order_relaxed);
	}
	GpuCheckpoints::Mark(vk_buffer, program.shader_hash);
	if (BarrierEveryCmdEnabled()) FullMemoryBarrier(vk_buffer);
	if (ScaleChainTrace::Detail()) {
		const auto& reg = cs_regs.cs_regs;
		ScaleChainTrace::Dispatch('d', program, resources, bindings, thread_group_x, thread_group_y, thread_group_z,
		                          reg.num_thread_x, reg.num_thread_y, reg.num_thread_z);
	}
	MemoryAudit::SetDispatch(bindings, thread_group_x, thread_group_y, thread_group_z);
	if (MemoryAudit::Window())
		MemoryAudit::Bindings(m_context, bindings, 'c', thread_group_x, thread_group_y, thread_group_z);
	if (GpuTimer::LabelsEnabled()) GpuTimer::LabelBegin(vk_buffer, 'c', program.shader_hash, 0);
	GpuTimer::ClothDispatch(vk_buffer);
	const uint32_t gpu_time = GpuTimer::BeginCommand(vk_buffer);
	// Upstream d4465faa7: an ordered-append (GDS ds_ordered_count) dispatch of one guest wave per group runs its groups in
	// launch order, one dispatchBase per group with a barrier in between, instead of in any order (the guest workgroup IDs
	// are kept).
	constexpr uint32_t DISPATCH_INITIATOR_ORDERED_APPEND_ENABLE = 1u << 3u;
	const uint64_t     group_threads = uint64_t {std::max(input_info.threads_num[0], 1u)} *
	                                   std::max(input_info.threads_num[1], 1u) *
	                                   std::max(input_info.threads_num[2], 1u);
	if ((mode & DISPATCH_INITIATOR_ORDERED_APPEND_ENABLE) != 0 && program.info.uses_gds &&
	    group_threads <= input_info.wave_size && !input_info.lds_storage) {
		uint64_t expanded = 0;
		for (uint32_t z = 0; z < thread_group_z; ++z) {
			for (uint32_t y = 0; y < thread_group_y; ++y) {
				for (uint32_t x = 0; x < thread_group_x; ++x) {
					if ((x | y | z) != 0u) {
						ShaderAccessBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
					}
					vk_buffer.dispatchBase(x, y, z, 1, 1, 1);
					expanded++;
				}
			}
		}
		Common::R3Diag::GetCounters().host_dispatches_issued.fetch_add(1, std::memory_order_relaxed);
		Common::R3Diag::GetCounters().dispatch_base_expanded.fetch_add(expanded, std::memory_order_relaxed);
	} else {
		vk_buffer.dispatch(thread_group_x, thread_group_y, thread_group_z);
		Common::R3Diag::GetCounters().host_dispatches_issued.fetch_add(1, std::memory_order_relaxed);
	}
	Common::DebugCounters::Add(Common::DebugCounters::Counter::Dispatches);
	sub_timer.emplace(DispatchSub::TailPost); // KYTY_TRACE_DISPATCH_CENSUS: to the binding reset
	if (GpuTimer::LabelsEnabled()) GpuTimer::LabelEnd(vk_buffer);
	if (gpu_time != ~0u) {
		// KYTY_TRACE_DISPATCH_WATCH: the watched shader's dispatches are timed per size (GPUTIME_TOP b = groups << 4 | 2).
		static const uint64_t watch_hash = [] {
			const char* value = std::getenv("KYTY_TRACE_DISPATCH_WATCH");
			return value != nullptr ? std::strtoull(value, nullptr, 16) : 0ull;
		}();
		const uint64_t b = program.shader_hash == watch_hash
		                       ? (uint64_t {thread_group_x} * thread_group_y * thread_group_z) << 4u | 2u
		                       : 0u;
		GpuTimer::EndCommand(vk_buffer, gpu_time, 'c', program.shader_hash, b);
	}
	m_context.GetBufferCache().DiagGpuDelayAfter(vk_buffer, program.shader_hash); // KYTY_DIAG_GPU_DELAY_HASHES (measurement only)
	{
		const DispatchSubTimer emitted_timer(DispatchSub::TailEmitted); // KYTY_TRACE_DISPATCH_CENSUS
		m_context.GetBufferCache().NoteCommandEmitted();
	}
	GpuCheckpoints::Mark(vk_buffer, ~program.shader_hash);
	if (twin_open) TwinDispatch::End(m_context, vk_buffer, program.shader_hash); // KYTY_DIAG_TWIN_DISPATCH: A's copy
	if (ComputeTrace::GuestWatchOn()) ComputeTrace::GuestWatch::Poll(m_context, program.shader_hash);
	if (ComputeTrace::ObjCensusOn()) ComputeTrace::ObjCensus::Poll();
	if (ComputeTrace::GuestPokeOn()) ComputeTrace::GuestPoke::Poll();
	if (ref_capture) {
		RefCapture::After(m_context, vk_buffer, program, bindings, resources);
	}
	if (ComputeTrace::ProxyCountsOn()) ComputeTrace::ProxyCountsDump(m_context, vk_buffer, program, input_info.stage.resources);
	if (ShadowWatch::on()) ShadowBindings(m_context,vk_buffer,program,bindings,true);
	if (GateSeq::active) SequenceBindings(m_context,vk_buffer,program,bindings,true);
	if (DebugStencilWindow()) ComputeTrace::CsImageDumpAfter(m_context, vk_buffer, program, bindings);
	if (!m_stencil_shadows.empty()) {
		FlushStencilShadows(vk_buffer);
	}
	if (DebugCaptureFrame().load()) {
		ComputeTrace::CaptureAfterDirect(m_context, buffer, vk_buffer, program, resources, thread_group_x, thread_group_y, thread_group_z);
	}
	// The removed host fence also ordered read-only dispatches before later writers.
	SetComputeAccessPending();
	if (!cct_pure) {
		sub_timer.emplace(DispatchSub::Reset);
		ResetBindings();
	}
}

void RenderExecutor::DispatchIndirect(uint64_t submit_id, CommandBuffer& buffer,
                                        uint64_t args_addr, uint32_t mode, bool async_compute) {
	GpuBurnAt(async_compute ? GpuBurnSite::DispatchAsync : GpuBurnSite::DispatchGfx); // as DispatchDirect's
	CleanDraws::NoteBreak(async_compute ? CleanDraws::BreakAsync : CleanDraws::BreakDispatch); // KYTY_TRACE_CLEAN_DRAWS
	DispatchCensusTimer census_timer(buffer.GetShaders().GetCs().cs_regs.data_addr, async_compute, true); // KYTY_TRACE_DISPATCH_CENSUS
	m_context.GetCommandScheduler().NoteGpuCommand();
	KYTY_PROFILER_BLOCK("Dispatch(indirect)");
	EXIT_IF(buffer.IsInvalid() || args_addr == 0 || (args_addr & 3u) != 0 ||
	        (mode & Pm4::COMPUTE_DISPATCH_INITIATOR_USE_THREAD_DIMENSIONS) != 0);
	m_context.GetCommandScheduler().PopPendingOperations();
	buffer.SetDebugInfo(static_cast<uint32_t>(CommandBufferDebugOp::DispatchIndirect), submit_id,
	                    static_cast<uint32_t>(args_addr), static_cast<uint32_t>(args_addr >> 32u),
	                    0, mode, buffer.GetShaders().GetCs().cs_regs.data_addr);
	Common::LockGuard lock(m_context.GetMutex());
	NoteComputeRunBreak("indirect");
	if (Common::ComputeOpt::DeadPfElision() != 0 && !m_flushing_pf) {
		EnsurePfHooksInstalled();
		FlushAllPendingPf("compute");
	}
	// Upstream be5915c24: an indirect dispatch whose CPU-visible arguments hold an empty group count does nothing on
	// the GPU, so it is dropped before its shader is prepared.
	vk::DispatchIndirectCommand args {};
	if (!m_context.GetBufferCache().HasGpuDirtyBytes(args_addr, sizeof(args)) &&
	    LibKernel::Memory::TryReadBacking(args_addr, &args, sizeof(args)) &&
	    (args.x == 0 || args.y == 0 || args.z == 0)) {
		Common::R3Diag::GetCounters().host_dispatches_skipped_zero.fetch_add(1, std::memory_order_relaxed);
		return;
	}
	const auto& cs_regs = buffer.GetShaders().GetCs();
	if (cs_regs.cs_regs.data_addr == 0) {
		// A dispatch without a program is dropped; logged (first 32, then every 1024th) because a register block
		// read before it was written leaves the program address at 0.
		static std::atomic<uint32_t> dropped {0};
		if (const auto n = dropped.fetch_add(1); n < 32u || n % 1024u == 0u) {
			std::fprintf(stderr, "DISPATCH_NO_PROGRAM indirect args=0x%llx n=%u frame=%u\n",
			             static_cast<unsigned long long>(args_addr), n, DebugPresentCount().load());
		}
		return;
	}
	if (ShaderComputeSkippedAsUnsupported(cs_regs)) {
		LogSkippedDispatch("indirect");
		return;
	}
	ShaderComputeInputInfo input_info {};
	input_info.async_compute = async_compute;
	census_timer.Mark(1);
	const auto compute_program = m_context.GetPipelineCache().GetComputeProgram(
	    cs_regs, buffer.GetRegisters().GetShaderRegisters(), input_info);
	// KYTY_DIAG_TWIN_DISPATCH: the other program of a selected dispatch, before anything of the dispatch is recorded.
	TwinDispatch::Twin twin;
	if (TwinDispatch::Enabled()) {
		twin = TwinDispatch::LookUp(m_context, cs_regs, buffer.GetRegisters().GetShaderRegisters(),
		                            input_info.stage.program->shader_hash, input_info);
	}
	if (ComputeTrace::ProxyPhaseOn()) ComputeTrace::ProxyPhaseNote(input_info.stage.program->shader_hash, input_info.stage.resources);
	census_timer.Mark(2);
	// KYTY_TRACE_REF_CAPTURE: claimed and its guest memory read before anything of the dispatch is recorded (see
	// RefCapture::Prefetch).
	const bool ref_capture = RefCapture::Claim(input_info.stage.program->shader_hash);
	if (ref_capture) RefCapture::Prefetch(cs_regs);
	buffer.EndRendering();
	census_timer.Mark(3);
	Common::VramAnomaly::CommandScope diag_command("DispatchIndirect",submit_id,compute_program.id);
    if (diag_command.active) Common::VramAnomaly::CurrentContext().frame=DebugPresentCount().load();
	auto& pipeline = m_context.GetPipelineCache().GetComputePipeline(input_info, compute_program);
	auto& bindings = m_compute_bindings;
	VillageWriter::ImageTag readProbe(input_info.stage.program->shader_hash,2);
    DecalGate::Proof decal_proof;
    if(input_info.stage.program->shader_hash==DecalGate::Shader && DecalGate::On()){
        DecalGate::Scope scope(&input_info.stage,decal_proof);
        PrepareBindings(input_info.stage, bindings);
    }else
    PrepareBindings(input_info.stage, bindings);
	census_timer.Mark(4);
	PreparedBindings* descriptor_stage = &bindings;
	FindBuffers(std::span {&descriptor_stage, 1u});
	const auto& program = *input_info.stage.program;
	if (Common::ComputeOpt::DeadPfElision() != 0 && !m_flushing_pf) {
		EnsurePfHooksInstalled();
		FlushAllPendingPf("compute");
	}
	g_compute_bind_epoch.fetch_add(1u, std::memory_order_relaxed);
	m_last_op_was_pure_compute = false;
	if (program.info.uses_dma) {
		m_context.PrepareBda();
	}
	BindSharedMemory(m_context, input_info, bindings, args_addr);
	if (program.info.uses_image_heap) {
		m_context.GetImageHeap().Rebind(*this);
	}
    if(decal_proof.accepted) {
        DecalGate::Inputs io{input_info.stage,bindings,m_context.GetBufferCache()};
        const auto status=DecalGate::Confirm(io,decal_proof);
        if(status!=DecalGate::Closed) {
            // Вне Scope: заново выполнить штатную подготовку со всеми полями.
            PrepareBindlessHeaps(input_info.stage,bindings);
        }
    }
	RebindImages(bindings);
	// Acquiring arguments can merge cache buffers; finalize shader bindings afterward.
	const auto [args_buffer, args_offset] = m_context.GetBufferCache().ObtainBuffer(
	    args_addr, sizeof(vk::DispatchIndirectCommand), false);
	EXIT_IF(args_buffer == nullptr || (args_offset & 3u) != 0);
	RebindBuffers(bindings);
	if (Common::ComputeOpt::DumpFrame() != 0u) {
		DumpComputeRunRow(program, bindings, 0u, 0u, 0u, mode,
		                  IsPureBufferComputeCached(program, input_info.lds_storage), true);
	}
	WgWetBefore(m_context,buffer,program,bindings);
	census_timer.Mark(5);
	CommitBindings(buffer, vk::PipelineBindPoint::eCompute, pipeline,
	               std::span {&descriptor_stage, 1u});
	const auto vk_buffer = buffer.Handle();
	const bool has_storage_writes = bindings.shared_memory.buffer != nullptr ||
	    HasShaderBufferWrites(input_info.stage) ||
	    program.has_address_writes || program.info.uses_dma ||
	    std::any_of(program.info.images.begin(), program.info.images.end(), [](const auto& image) {
		    return image.written && image.resource_class ==
		                                ShaderRecompiler::IR::ImageResourceClass::Storage;
	    });
	const bool after_dispatch = ComputeAccessPending() && ComputeHazardCovered() &&
	                            bindings.shared_memory.buffer == nullptr;

	if (has_storage_writes && !after_dispatch) {
		ShaderWriteHazardBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
		NoteComputeHazardBarrier();
	}
	vk::MemoryBarrier barrier {};
	barrier.srcAccessMask = vk::AccessFlagBits::eShaderWrite | vk::AccessFlagBits::eTransferWrite;
	barrier.dstAccessMask = vk::AccessFlagBits::eIndirectCommandRead;
	vk_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eAllGraphics |
	                              vk::PipelineStageFlagBits::eComputeShader |
	                              vk::PipelineStageFlagBits::eTransfer,
	                          vk::PipelineStageFlagBits::eDrawIndirect, {},
	                          1, &barrier, 0, nullptr, 0, nullptr);
	census_timer.Mark(6);
	// KYTY_TRACE_REF_CAPTURE: the group counts are GPU-side: a GPU copy of the arguments goes to the capture
	// (dispatch_args.bin).
	if (ref_capture) {
		RefCapture::BeforeIndirect(m_context, vk_buffer, cs_regs, input_info, program, bindings,
		                           *input_info.stage.resources, args_buffer->Handle(), args_offset);
	}
	if (ShadowWatch::on()) ShadowBindings(m_context,vk_buffer,program,bindings,false);
	if (GateSeq::active) SequenceBindings(m_context,vk_buffer,program,bindings,false);
	if (DebugCaptureFrame().load()) ComputeTrace::CapturePreIndirect(m_context, buffer, vk_buffer, program, *input_info.stage.resources);
	// KYTY_DIAG_TWIN_DISPATCH: B first, between copies of what the dispatch writes; A below runs on the originals.
	const bool twin_open =
	    twin.program != nullptr &&
	    TwinDispatch::Begin(m_context, vk_buffer, twin, program, pipeline, bindings, *input_info.stage.resources,
	                        input_info.stage.specialization,
	                        [command = vk_buffer, args = args_buffer->Handle(), offset = args_offset] {
		                        command.dispatchIndirect(args, offset);
	                        });
	vk_buffer.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline.pipeline);
	GpuCheckpoints::Mark(vk_buffer, input_info.stage.program->shader_hash);
	if (BarrierEveryCmdEnabled()) FullMemoryBarrier(vk_buffer);
	if (ScaleChainTrace::Detail()) {
		const auto& reg = cs_regs.cs_regs;
		ScaleChainTrace::Dispatch('i', program, *input_info.stage.resources, bindings, 0u, 0u, 0u,
		                          reg.num_thread_x, reg.num_thread_y, reg.num_thread_z);
	}
	// This shader did not occur on the three fixed frames in the top-30 capture.
	// Read only its indirect arguments in this diagnostic build.
	static const char* probe_args_dir = std::getenv("KYTY_MEMORY_PROBE_ARGS");
	if (probe_args_dir != nullptr && program.shader_hash == 0x87815a1bd40f15feull) {
		const auto frame = DebugPresentCount().load(std::memory_order_relaxed);
		const auto offset = MemoryAudit::Offset(frame);
		static uint32_t sequence = 0;
		if (offset < 1100u && sequence < 24u) {
			char file[112];
			std::snprintf(file, sizeof(file), "/probe-args-%u-%u-%016llx-%016llx.bin", frame, sequence++,
			              MemoryAudit::Hex(program.shader_hash), MemoryAudit::Hex(program.audit_module_hash));
			DebugQueueBufferDump(m_context.GetGraphics(), vk_buffer, args_buffer->Handle(), args_offset,
			                     sizeof(vk::DispatchIndirectCommand), std::string(probe_args_dir) + file);
		}
	}
	MemoryAudit::SetDispatch(bindings, 0, 0, 0);
	if (MemoryAudit::Window()) {
		MemoryAudit::Bindings(m_context, bindings, 'i');
		MemoryAudit::Buf('i', program.shader_hash, static_cast<unsigned>(program.stage), "indirect", 0, "R",
		                 args_buffer->Handle(), args_offset, args_addr, sizeof(vk::DispatchIndirectCommand));
	}
	if (GpuTimer::LabelsEnabled()) GpuTimer::LabelBegin(vk_buffer, 'c', program.shader_hash, 1);
	GpuTimer::ClothDispatch(vk_buffer);
	const uint32_t gpu_time = GpuTimer::BeginCommand(vk_buffer);
	vk_buffer.dispatchIndirect(args_buffer->Handle(), args_offset);
	Common::DebugCounters::Add(Common::DebugCounters::Counter::Dispatches);
	Common::R3Diag::GetCounters().host_dispatches_issued.fetch_add(1, std::memory_order_relaxed);
	if (GpuTimer::LabelsEnabled()) GpuTimer::LabelEnd(vk_buffer);
	if (gpu_time != ~0u) GpuTimer::EndCommand(vk_buffer, gpu_time, 'c', program.shader_hash, 1);
	m_context.GetBufferCache().DiagGpuDelayAfter(vk_buffer, program.shader_hash); // KYTY_DIAG_GPU_DELAY_HASHES (measurement only)
	m_context.GetBufferCache().NoteCommandEmitted();
	GpuCheckpoints::Mark(vk_buffer, ~input_info.stage.program->shader_hash);
	if (twin_open) TwinDispatch::End(m_context, vk_buffer, program.shader_hash); // KYTY_DIAG_TWIN_DISPATCH: A's copy
	if (ComputeTrace::GuestWatchOn()) ComputeTrace::GuestWatch::Poll(m_context, program.shader_hash);
	if (ComputeTrace::ObjCensusOn()) ComputeTrace::ObjCensus::Poll();
	if (ComputeTrace::GuestPokeOn()) ComputeTrace::GuestPoke::Poll();
	if (ref_capture) {
		RefCapture::After(m_context, vk_buffer, program, bindings, *input_info.stage.resources);
	}
	if (ShadowWatch::on()) ShadowBindings(m_context,vk_buffer,program,bindings,true);
	if (GateSeq::active) SequenceBindings(m_context,vk_buffer,program,bindings,true);
	if (Common::CutsceneVisual::FixStencilDirtyAndIndirect() && !m_stencil_shadows.empty()) {
		FlushStencilShadows(vk_buffer);
	}
	if (DebugCaptureFrame().load()) {
		ComputeTrace::CaptureAfterIndirect(m_context, buffer, vk_buffer, program, *input_info.stage.resources, args_addr, *args_buffer, args_offset);
	}
	SetComputeAccessPending();
	ResetBindings();
}

} // namespace Libs::Graphics
