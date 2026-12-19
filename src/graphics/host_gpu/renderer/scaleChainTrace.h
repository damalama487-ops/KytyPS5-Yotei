#pragma once

#include "graphics/host_gpu/renderer/debugSample.h"
#include "graphics/host_gpu/renderer/pipeline/descriptors.h"
#include "graphics/guest_gpu/command_processor/passCensus.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <fmt/format.h>
#include <string>

namespace Libs::Graphics::ScaleChainTrace {
inline std::atomic_uint world_frame {0};
inline thread_local uint16_t pass_id = 0;

inline bool Enabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_SCALE_CHAIN");
		return value != nullptr && value[0] == '1';
	}();
	return enabled;
}

inline bool Detail() {
	if (!Enabled()) return false;
	const uint32_t first = world_frame.load(std::memory_order_relaxed);
	const uint32_t frame = DebugPresentCount().load(std::memory_order_relaxed);
	return first != 0 && frame >= first + 370u && frame < first + 373u;
}

inline void AppendImage(std::string& line, const char* role, uint32_t slot, const ImageInfo& info,
                        uint32_t mip, uint32_t layer) {
	line += fmt::format(" {}{}={:#x}:{}x{}x{}:{}/{}/{}:{:#x}:", role, slot,
	                    info.data.address, info.extent.width, info.extent.height, info.extent.depth,
	                    static_cast<uint32_t>(info.guest_format), mip, layer, info.data.size);
	// A resolved view may have been remapped into a larger alias. Its base level then uses
	// that image's numbering, which may exceed the original descriptor's levels.
	if (mip < info.resources.levels && mip < info.mip_layout.size()) {
		const auto extent = info.MipExtent(mip);
		line += fmt::format("{}x{}x{}", extent.width, extent.height, extent.depth);
	} else {
		line += "remapped";
	}
}

template <class Program, class Resources>
void AppendShaderImages(std::string& line, const Program& program, const Resources& resources,
                        const PreparedBindings& bindings) {
	for (uint32_t slot = 0; slot < program.info.images.size(); ++slot) {
		const auto& ir = program.info.images[slot];
		const auto r = DecodeNativeDescriptor<ShaderTextureResource>(resources.images[slot]);
		if (r.IsNull()) continue;
		line += fmt::format(" {}{}={:#x}:{}x{}x{}:{}/{}/{}/{}", ir.written ? "rw" : "in", slot,
		                    r.Base40(), uint32_t {r.Width5()} + 1u, uint32_t {r.Height5()} + 1u,
		                    uint32_t {r.Depth()} + 1u, static_cast<uint32_t>(r.Format()),
		                    uint32_t {r.BaseLevel()}, uint32_t {r.LastLevel()}, uint32_t {r.BaseArray5()});
		if (slot < bindings.images.size() && bindings.images[slot].image_id) {
			const auto& desc = bindings.images[slot].desc;
			AppendImage(line, "view", slot, desc.info, desc.view_info.base_level, desc.view_info.base_layer);
		}
	}
}

template <class Program, class Resources>
void Dispatch(char kind, const Program& program, const Resources& resources,
              const PreparedBindings& bindings, uint32_t x, uint32_t y, uint32_t z,
              uint32_t local_x, uint32_t local_y, uint32_t local_z) {
	const auto pass = PassCensus::PassName(pass_id);
	std::string line = fmt::format("SCALE_CS frame={} [{}] hash={:016x} type={} groups={}x{}x{} local={}x{}x{}",
	                               DebugPresentCount().load(), pass, program.shader_hash, kind, x, y, z,
	                               std::max(local_x,1u), std::max(local_y,1u), std::max(local_z,1u));
	AppendShaderImages(line, program, resources, bindings);
	if (pass.find("FSR") != std::string::npos) {
		for (size_t i = 0; i < bindings.buffer_sources.size(); ++i) {
			const auto& b = bindings.buffer_sources[i];
			if (b.size != 0) line += fmt::format(" cb{}={:#x}:{:#x}", i, b.address, b.size);
		}
		line += " push=";
		for (const auto word : bindings.shader_data) line += fmt::format("{:08x},", word);
	}
	std::fprintf(stderr, "%s\n", line.c_str());
}
}
