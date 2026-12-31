// SPDX-License-Identifier: GPL-2.0-only
// Runtime dynamic loader and Vulkan integration for user-supplied NVIDIA Streamline v2.14.16
// (DLSS Frame Generation + DLSS Super Resolution + Streamline Reflex/PCL).
// GPL-2.0 clean: zero proprietary NVIDIA headers, static libs, DLLs, or auto-downloaders.

#include "graphics/presentation/streamlineDlss.h"

#include "common/envRead.h"
#include "graphics/host_gpu/renderer/commandRecorder.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <type_traits>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#ifdef MemoryBarrier
#undef MemoryBarrier
#endif
#endif

namespace Libs::Graphics::StreamlineDlss {
namespace {

using namespace Core;

using PfnSlInit                   = int32_t (*)(const SlPreferences*, uint64_t);
using PfnSlShutdown               = int32_t (*)();
using PfnSlIsFeatureSupported     = int32_t (*)(uint32_t, const SlAdapterInfo*);
using PfnSlGetFeatureRequirements = int32_t (*)(uint32_t, SlFeatureRequirements*);
using PfnSlGetFeatureFunction     = int32_t (*)(uint32_t, const char*, void**);
using PfnSlGetNewFrameToken       = int32_t (*)(void**, const uint32_t*);
using PfnSlSetConstants           = int32_t (*)(const SlConstants*, const void*, const SlViewportHandle*);
using PfnSlSetTagForFrame         = int32_t (*)(const void*, const SlViewportHandle*, const SlResourceTag*, uint32_t, void*);
using PfnSlDlssgSetOptions        = int32_t (*)(const SlViewportHandle*, const SlDlssgOptions*);
using PfnSlDlssgGetState          = int32_t (*)(const SlViewportHandle*, SlDlssgState*, const SlDlssgOptions*);
using PfnSlReflexSetOptions       = int32_t (*)(const SlReflexOptions*);
using PfnSlReflexSleep            = int32_t (*)(const void*);
using PfnSlPclSetMarker           = int32_t (*)(uint32_t, const void*);
using PfnSlEvaluateFeature        = int32_t (*)(uint32_t, const void*, const SlBase**, uint32_t, void*);
using PfnSlFreeResources          = int32_t (*)(uint32_t, const SlViewportHandle*);
using PfnSlDlssSetOptions         = int32_t (*)(const SlViewportHandle*, const SlDlssOptions*);

struct State {
#if defined(_WIN32)
	HMODULE dll = nullptr;
#endif
	PfnSlInit                   slInit                   = nullptr;
	PfnSlShutdown               slShutdown               = nullptr;
	PfnSlIsFeatureSupported     slIsFeatureSupported     = nullptr;
	PfnSlGetFeatureRequirements slGetFeatureRequirements = nullptr;
	PfnSlGetFeatureFunction     slGetFeatureFunction     = nullptr;
	PfnSlGetNewFrameToken       slGetNewFrameToken       = nullptr;
	PfnSlSetConstants           slSetConstants           = nullptr;
	PfnSlSetTagForFrame         slSetTagForFrame         = nullptr;
	PfnSlDlssgSetOptions        slDLSSGSetOptions        = nullptr;
	PfnSlDlssgGetState          slDLSSGGetState          = nullptr;
	PfnSlReflexSetOptions       slReflexSetOptions       = nullptr;
	PfnSlReflexSleep            slReflexSleep            = nullptr;
	PfnSlPclSetMarker           slPCLSetMarker           = nullptr;
	PfnSlEvaluateFeature        slEvaluateFeature        = nullptr;
	PfnSlFreeResources          slFreeResources          = nullptr;
	PfnSlDlssSetOptions         slDLSSSetOptions         = nullptr;

	void*                                 last_token        = nullptr;
	void*                                 acquire_token     = nullptr;
	uint32_t                              presented_last    = 1;
	uint32_t                              dlssg_status      = 0;
	bool                                  logged_inputs     = false;
	bool                                  reflex_sleep_opt  = false;
	std::chrono::steady_clock::time_point fps_win_start {};
	uint64_t                              fps_win_presented = 0;
	double                                measured_fg_fps   = 0.0;

	std::atomic<bool> initialized {false};
	std::atomic<bool> active {false};
	std::atomic<bool> sr_active {false};
	std::atomic<bool> native_reflex_active {false};

	bool                     fg_loaded          = false;
	bool                     sr_loaded          = false;
	uint32_t                 max_gen            = 1;
	uint32_t                 target_mult        = 2;
	uint32_t                 frame_index        = 0;
	uint64_t                 total_presented    = 0;
	uint32_t                 sl_reflex_mode     = kReflexOff;
	std::string              resolved_dir;
	std::vector<std::string> req_inst_exts;
	std::vector<std::string> req_dev_exts;

	std::mutex      inputs_mutex;
	std::mutex      sl_api_mutex; // Serializes Streamline APIs across Render (SR) and Present (FG) threads.
	SceneAttachment last_depth {};
	SceneAttachment last_mvec {};
	SceneAttachment last_color_in {};
	Fsr3Constants   last_fsr3 {};
	bool            fsr3_fresh        = false;
	bool            fg_ever_ready     = false;
	uint32_t        fsr3_stale_frames = 0;
	bool            queried_max_gen   = false;
	GraphicContext* gfx_ctx           = nullptr;

	struct SnapImage {
		VulkanImage   img {};
		vk::ImageView view        = nullptr;
		vk::Format    format      = vk::Format::eUndefined;
		uint32_t      width       = 0;
		uint32_t      height      = 0;
		bool          initialized = false;
	};
	static constexpr uint32_t         kSnapSlots = 4u;
	std::array<SnapImage, kSnapSlots> snap_depth {};
	std::array<SnapImage, kSnapSlots> snap_mvec {};
	uint32_t                          snap_cursor = 0u;
	bool                              opts_applied = false;
	SlDlssgOptions                    last_opts {};

	uint32_t          sr_mode            = kDlssModeMaxQuality;
	bool              sr_opts_applied    = false;
	SlDlssOptions     last_sr_opts {};
	std::deque<void*> sr_tokens;
	uint64_t          sr_evals           = 0;
	uint32_t          sr_last_eval_frame = 0;
	bool              sr_logged_inputs   = false;
	bool              sr_logged_err      = false;
	bool              sr_logged_dlaa_drs = false;
	bool              sr_prep_fresh      = false;
};

State g_sl;

void SlLogCallback(uint32_t type, const char* msg) {
	if (msg == nullptr) return;
	if (type >= 1u) {
		std::fprintf(stderr, "STREAMLINE[%s]: %s\n", type == 2u ? "ERR" : "WARN", msg);
	}
}

std::string FormatMissingList(const std::vector<std::string>& missing) {
	std::string out;
	for (size_t i = 0; i < missing.size(); ++i) {
		if (i > 0) out += ", ";
		out += missing[i];
	}
	return out;
}

std::filesystem::path CandidateStreamlineInput() {
	if (const char* env = std::getenv("KYTY_STREAMLINE_DIR"); env != nullptr && env[0] != '\0') {
		return std::filesystem::path(env);
	}
	return {};
}

bool HasExt(const std::vector<const char*>& list, const char* name) {
	for (const char* e: list) {
		if (e != nullptr && std::strcmp(e, name) == 0) return true;
	}
	return false;
}

bool IsExtAvailable(const std::vector<vk::ExtensionProperties>& avail, const char* name) {
	for (const auto& e: avail) {
		if (std::strcmp(e.extensionName.data(), name) == 0) return true;
	}
	return false;
}

bool IsDepthVkFormat(vk::Format f) noexcept {
	return f == vk::Format::eD16Unorm || f == vk::Format::eD32Sfloat ||
	       f == vk::Format::eD16UnormS8Uint || f == vk::Format::eD24UnormS8Uint ||
	       f == vk::Format::eD32SfloatS8Uint;
}

vk::ImageAspectFlags BarrierAspectForFormat(vk::Format f) noexcept {
	if (f == vk::Format::eD16UnormS8Uint || f == vk::Format::eD24UnormS8Uint ||
	    f == vk::Format::eD32SfloatS8Uint) {
		return vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil;
	}
	return IsDepthVkFormat(f) ? vk::ImageAspectFlagBits::eDepth : vk::ImageAspectFlagBits::eColor;
}

bool IsHdrColorVkFormat(vk::Format f) noexcept {
	return f == vk::Format::eR16G16B16A16Sfloat || f == vk::Format::eB10G11R11UfloatPack32 ||
	       f == vk::Format::eR32G32B32A32Sfloat;
}

void DestroySnapImage(State::SnapImage& s) {
	if (g_sl.gfx_ctx == nullptr) return;
	if (s.img.image != nullptr) {
		std::scoped_lock lock(g_sl.inputs_mutex);
		if (g_sl.last_depth.image == s.img.image) {
			g_sl.last_depth = {};
			g_sl.fsr3_fresh = false;
		}
		if (g_sl.last_mvec.image == s.img.image) {
			g_sl.last_mvec = {};
			g_sl.fsr3_fresh = false;
		}
	}
	if ((s.view != nullptr || s.img.image != nullptr) && g_sl.gfx_ctx->device != nullptr) {
		CommandRecorder::DrainBeforeDestroy();
		g_sl.gfx_ctx->queue_mutex.Lock();
		(void)g_sl.gfx_ctx->device.waitIdle();
		g_sl.gfx_ctx->queue_mutex.Unlock();
	}
	if (s.view != nullptr && g_sl.gfx_ctx->device != nullptr) {
		g_sl.gfx_ctx->device.destroyImageView(s.view, nullptr);
		s.view = nullptr;
	}
	if (s.img.image != nullptr) {
		g_sl.gfx_ctx->DestroyImageNow(s.img);
	}
	s.width       = 0;
	s.height      = 0;
	s.format      = vk::Format::eUndefined;
	s.initialized = false;
}

bool EnsureSnapImage(State::SnapImage& s, uint32_t w, uint32_t h, vk::Format fmt) {
	if (g_sl.gfx_ctx == nullptr || g_sl.gfx_ctx->device == nullptr || g_sl.gfx_ctx->allocator == nullptr ||
	    w == 0 || h == 0 || fmt == vk::Format::eUndefined) {
		return false;
	}
	if (s.img.image != nullptr && s.view != nullptr && s.width == w && s.height == h && s.format == fmt) {
		return true;
	}
	DestroySnapImage(s);
	vk::ImageCreateInfo info {};
	info.imageType     = vk::ImageType::e2D;
	info.format        = fmt;
	info.extent        = vk::Extent3D {w, h, 1u};
	info.mipLevels     = 1u;
	info.arrayLayers   = 1u;
	info.samples       = vk::SampleCountFlagBits::e1;
	info.tiling        = vk::ImageTiling::eOptimal;
	info.usage         = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled;
	info.sharingMode   = vk::SharingMode::eExclusive;
	info.initialLayout = vk::ImageLayout::eUndefined;
	if (!g_sl.gfx_ctx->CreateImage(info, s.img)) return false;
	vk::ImageViewCreateInfo vi {};
	vi.image    = s.img.image;
	vi.viewType = vk::ImageViewType::e2D;
	vi.format   = fmt;
	vi.subresourceRange = {
	    IsDepthVkFormat(fmt) ? vk::ImageAspectFlagBits::eDepth : vk::ImageAspectFlagBits::eColor,
	    0u, 1u, 0u, 1u,
	};
	if (g_sl.gfx_ctx->device.createImageView(&vi, nullptr, &s.view) != vk::Result::eSuccess) {
		DestroySnapImage(s);
		return false;
	}
	s.width       = w;
	s.height      = h;
	s.format      = fmt;
	s.initialized = false;
	return true;
}

// Batched snapshot of depth + motion vectors into private 4-slot ring images with DRS-clamped extents
// and narrowed barriers (avoids black flashes / Present UAF without touching 4K HUD-less copies).
void SnapshotPairToPrivate(vk::CommandBuffer cmd,
                           const SceneAttachment& src0, State::SnapImage& dst0, SceneAttachment& out0,
                           const SceneAttachment& src1, State::SnapImage& dst1, SceneAttachment& out1,
                           uint32_t copy_w, uint32_t copy_h) {
	out0 = src0;
	out1 = src1;
	if (cmd == nullptr) return;
	struct Entry {
		const SceneAttachment* src;
		State::SnapImage*      dst;
		SceneAttachment*       out;
		vk::ImageLayout        src_lay;
		vk::ImageAspectFlags   copy_aspect;
		vk::ImageAspectFlags   bar_aspect;
		uint32_t               cw;
		uint32_t               ch;
	};
	Entry    entries[2] {};
	uint32_t n = 0u;
	auto try_add = [&](const SceneAttachment& src, State::SnapImage& dst, SceneAttachment& out) {
		if (src.image == nullptr || src.width == 0u || src.height == 0u) return;
		if (!EnsureSnapImage(dst, src.width, src.height, src.format)) return;
		const uint32_t cw = (copy_w > 0u && copy_w < src.width) ? copy_w : src.width;
		const uint32_t ch = (copy_h > 0u && copy_h < src.height) ? copy_h : src.height;
		entries[n++] = {
		    &src,
		    &dst,
		    &out,
		    (src.layout != vk::ImageLayout::eUndefined) ? src.layout : vk::ImageLayout::eGeneral,
		    IsDepthVkFormat(src.format) ? vk::ImageAspectFlagBits::eDepth : vk::ImageAspectFlagBits::eColor,
		    BarrierAspectForFormat(src.format),
		    cw,
		    ch,
		};
	};
	try_add(src0, dst0, out0);
	try_add(src1, dst1, out1);
	if (n == 0u) return;

	constexpr vk::PipelineStageFlags kSnapStages =
	    vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eFragmentShader |
	    vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eEarlyFragmentTests |
	    vk::PipelineStageFlagBits::eLateFragmentTests | vk::PipelineStageFlagBits::eTransfer;
	vk::ImageMemoryBarrier pre[4] {};
	vk::ImageMemoryBarrier post[4] {};
	uint32_t               bc = 0u;
	auto make_b = [](vk::Image img, vk::ImageAspectFlags aspect, vk::AccessFlags sa, vk::AccessFlags da,
	                 vk::ImageLayout ol, vk::ImageLayout nl_) {
		vk::ImageMemoryBarrier b {};
		b.srcAccessMask       = sa;
		b.dstAccessMask       = da;
		b.oldLayout           = ol;
		b.newLayout           = nl_;
		b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		b.image               = img;
		b.subresourceRange    = {aspect, 0u, 1u, 0u, 1u};
		return b;
	};
	for (uint32_t i = 0u; i < n; ++i) {
		const auto& e = entries[i];
		pre[bc]  = make_b(e.src->image, e.bar_aspect,
		                  vk::AccessFlagBits::eMemoryWrite | vk::AccessFlagBits::eShaderRead,
		                  vk::AccessFlagBits::eTransferRead, e.src_lay,
		                  vk::ImageLayout::eTransferSrcOptimal);
		post[bc] = make_b(e.src->image, e.bar_aspect, vk::AccessFlagBits::eTransferRead,
		                  vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eMemoryRead |
		                      vk::AccessFlagBits::eMemoryWrite,
		                  vk::ImageLayout::eTransferSrcOptimal, e.src_lay);
		++bc;
		pre[bc]  = make_b(e.dst->img.image, e.bar_aspect,
		                  e.dst->initialized ? vk::AccessFlagBits::eShaderRead : vk::AccessFlags {},
		                  vk::AccessFlagBits::eTransferWrite,
		                  e.dst->initialized ? vk::ImageLayout::eShaderReadOnlyOptimal
		                                     : vk::ImageLayout::eUndefined,
		                  vk::ImageLayout::eTransferDstOptimal);
		post[bc] = make_b(e.dst->img.image, e.bar_aspect, vk::AccessFlagBits::eTransferWrite,
		                  vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eMemoryRead,
		                  vk::ImageLayout::eTransferDstOptimal, vk::ImageLayout::eShaderReadOnlyOptimal);
		++bc;
	}
	cmd.pipelineBarrier(kSnapStages, vk::PipelineStageFlagBits::eTransfer, {}, 0, nullptr, 0, nullptr, bc, pre);
	for (uint32_t i = 0u; i < n; ++i) {
		const auto& e = entries[i];
		vk::ImageCopy region {
		    {e.copy_aspect, 0u, 0u, 1u}, {0, 0, 0},
		    {e.copy_aspect, 0u, 0u, 1u}, {0, 0, 0},
		    {e.cw, e.ch, 1u},
		};
		cmd.copyImage(e.src->image, vk::ImageLayout::eTransferSrcOptimal,
		              e.dst->img.image, vk::ImageLayout::eTransferDstOptimal, 1, &region);
	}
	cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, kSnapStages, {}, 0, nullptr, 0, nullptr, bc, post);
	for (uint32_t i = 0u; i < n; ++i) {
		const auto& e = entries[i];
		e.dst->initialized = true;
		*e.out = {
		    e.dst->img.image,
		    e.dst->view,
		    e.dst->format,
		    vk::ImageLayout::eShaderReadOnlyOptimal,
		    vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled,
		    e.dst->width,
		    e.dst->height,
		};
	}
}

void EmitPclMarkerLocked(uint32_t marker, void* token) noexcept {
	if (g_sl.slPCLSetMarker != nullptr && token != nullptr) {
		(void)g_sl.slPCLSetMarker(marker, token);
	}
}

} // namespace

bool FgRequested() noexcept {
	// Лаунчер задаёт режим до запуска. В обработчике каждой команды остаётся только чтение.
	static const bool requested = ParseBoolFlag(std::getenv("KYTY_DLSS_FG"));
	return requested;
}

bool SrRequested() noexcept {
	return ParseBoolFlag(std::getenv("KYTY_DLSS_SR"));
}

bool Requested() noexcept {
	return FgRequested();
}

bool IsInitialized() noexcept {
	return g_sl.initialized.load(std::memory_order_acquire);
}

bool FgActive() noexcept {
	return g_sl.active.load(std::memory_order_acquire);
}

bool SrActive() noexcept {
	return g_sl.sr_active.load(std::memory_order_acquire);
}

bool Active() noexcept {
	return FgActive() || SrActive();
}

uint32_t RequestedNativeReflexMode() noexcept {
	if (FgRequested() || IsInitialized()) {
		return kReflexOff;
	}
	return ParseReflexMode(std::getenv("KYTY_NVIDIA_REFLEX"), false);
}

bool NativeReflexActive() noexcept {
	return g_sl.native_reflex_active.load(std::memory_order_acquire);
}

void SetNativeReflexActive(bool active) noexcept {
	g_sl.native_reflex_active.store(active, std::memory_order_release);
}

const char* SrModeName() noexcept {
	return SrActive() ? SrModeToString(g_sl.sr_mode) : "Off";
}

uint32_t TargetMultiplier() noexcept {
	return ParseFgMultiplier(std::getenv("KYTY_DLSS_FG_MULT"));
}

std::string ResolvedDirectory() {
	if (!g_sl.resolved_dir.empty()) return g_sl.resolved_dir;
	const auto st = InspectStreamlineDir(CandidateStreamlineInput());
	return st.resolved_bin_dir.string();
}

OverlayStats GetOverlayStats() noexcept {
	OverlayStats out {};
	out.active        = FgActive();
	out.target_mult   = g_sl.target_mult;
	out.sr_active     = SrActive();
	out.sr_mode       = out.sr_active ? SrModeToString(g_sl.sr_mode) : "Off";
	out.reflex_active = out.active ? (g_sl.sl_reflex_mode != kReflexOff) : NativeReflexActive();
	out.reflex_mode   = out.active ? ReflexModeToString(g_sl.sl_reflex_mode)
	                               : (NativeReflexActive() ? ReflexModeToString(RequestedNativeReflexMode()) : "Off");
	if (!out.active && !out.sr_active) return out;
	std::scoped_lock lock(g_sl.inputs_mutex);
	out.presented_last  = g_sl.presented_last;
	out.status          = g_sl.dlssg_status;
	out.has_depth       = (g_sl.last_depth.image != nullptr);
	out.has_mvec        = (g_sl.last_mvec.image != nullptr);
	out.total_presented = g_sl.total_presented;
	out.fg_fps          = g_sl.measured_fg_fps;
	out.sr_evals        = g_sl.sr_evals;
	return out;
}

void* ReservePreInitGuard(uint64_t address, size_t size) noexcept {
#if defined(_WIN32)
	auto*          list = new std::vector<void*>();
	SYSTEM_INFO    si {};
	GetSystemInfo(&si);
	const uint64_t gran = si.dwAllocationGranularity != 0 ? static_cast<uint64_t>(si.dwAllocationGranularity) : 0x10000ull;
	const uint64_t end  = address + static_cast<uint64_t>(size);
	uint64_t       cur  = address;
	while (cur < end) {
		MEMORY_BASIC_INFORMATION mbi {};
		if (VirtualQuery(reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(cur)), &mbi, sizeof(mbi)) == 0 ||
		    mbi.RegionSize == 0) {
			break;
		}
		const uint64_t reg_base = reinterpret_cast<uint64_t>(mbi.BaseAddress);
		const uint64_t reg_end  = std::min<uint64_t>(end, reg_base + static_cast<uint64_t>(mbi.RegionSize));
		if (mbi.State == MEM_FREE && reg_end > cur) {
			const uint64_t aligned_start = (cur + gran - 1ull) & ~(gran - 1ull);
			const uint64_t aligned_end   = reg_end & ~(gran - 1ull);
			if (aligned_end > aligned_start) {
				if (void* p = VirtualAlloc(reinterpret_cast<LPVOID>(static_cast<uintptr_t>(aligned_start)),
				                           static_cast<SIZE_T>(aligned_end - aligned_start),
				                           MEM_RESERVE, PAGE_NOACCESS);
				    p != nullptr) {
					list->push_back(p);
				}
			}
		}
		if (reg_end <= cur) break;
		cur = reg_end;
	}
	return list;
#else
	(void)address;
	(void)size;
	return nullptr;
#endif
}

void ReleasePreInitGuard(void* guard) noexcept {
#if defined(_WIN32)
	if (guard != nullptr) {
		auto* list = static_cast<std::vector<void*>*>(guard);
		for (void* p: *list) {
			VirtualFree(p, 0, MEM_RELEASE);
		}
		delete list;
	}
#else
	(void)guard;
#endif
}

bool InitBeforeVulkan(PFN_vkGetInstanceProcAddr& get_instance_proc_addr, bool force_check) {
#if !defined(_WIN32)
	(void)get_instance_proc_addr;
	(void)force_check;
	return false;
#else
	const bool want_fg = force_check || FgRequested();
	const bool want_sr = force_check || SrRequested();
	if (!want_fg) return false;
	if (g_sl.initialized.load(std::memory_order_acquire)) return true;

	const auto input_dir = CandidateStreamlineInput();
	if (input_dir.empty()) {
		std::fprintf(stderr, "STREAMLINE: KYTY_STREAMLINE_DIR is not set; falling back to standard Vulkan path\n");
		return false;
	}
	const auto dir_status = InspectStreamlineDir(input_dir);
	g_sl.resolved_dir     = dir_status.resolved_bin_dir.string();
	if (!dir_status.dir_exists) {
		std::fprintf(stderr, "STREAMLINE: directory '%s' does not exist; falling back to standard Vulkan path\n",
		             g_sl.resolved_dir.c_str());
		return false;
	}
	if (!dir_status.fg_ready) {
		std::fprintf(stderr,
		             "STREAMLINE: missing required DLL(s) in '%s': %s "
		             "(download official Streamline v2.14.16 from https://github.com/NVIDIA-RTX/Streamline/releases); "
		             "falling back to standard Vulkan path\n",
		             g_sl.resolved_dir.c_str(), FormatMissingList(dir_status.missing_fg).c_str());
		return false;
	}
	const bool load_fg = true;
	const bool load_sr = want_sr && dir_status.missing_sr.empty();
	if (want_sr && !load_sr) {
		std::fprintf(stderr,
		             "STREAMLINE_SR: optional DLL(s) missing in '%s': %s; "
		             "DLSS SR will fall back to game FSR3 while DLSS FG stays enabled (Decision 2-A)\n",
		             g_sl.resolved_dir.c_str(), FormatMissingList(dir_status.missing_sr).c_str());
	}

	const auto dir             = dir_status.resolved_bin_dir;
	const auto interposer_path = (dir / "sl.interposer.dll").wstring();
	g_sl.dll = LoadLibraryExW(interposer_path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (g_sl.dll == nullptr) {
		std::fprintf(stderr, "STREAMLINE: LoadLibraryExW('%s') failed (err=%lu)\n",
		             g_sl.resolved_dir.c_str(), static_cast<unsigned long>(GetLastError()));
		return false;
	}

	auto load = [&](auto& fn, const char* sym) -> bool {
		fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(GetProcAddress(g_sl.dll, sym));
		if (fn == nullptr) {
			std::fprintf(stderr, "STREAMLINE: missing export '%s' in sl.interposer.dll\n", sym);
			return false;
		}
		return true;
	};
	auto sl_vk_get_inst = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(g_sl.dll, "vkGetInstanceProcAddr"));
	if (!load(g_sl.slInit, "slInit") || !load(g_sl.slShutdown, "slShutdown") ||
	    !load(g_sl.slIsFeatureSupported, "slIsFeatureSupported") ||
	    !load(g_sl.slGetFeatureRequirements, "slGetFeatureRequirements") ||
	    !load(g_sl.slGetFeatureFunction, "slGetFeatureFunction") ||
	    !load(g_sl.slGetNewFrameToken, "slGetNewFrameToken") ||
	    !load(g_sl.slSetConstants, "slSetConstants") ||
	    !load(g_sl.slSetTagForFrame, "slSetTagForFrame") ||
	    sl_vk_get_inst == nullptr) {
		FreeLibrary(g_sl.dll);
		g_sl.dll = nullptr;
		return false;
	}
	if (load_sr) {
		(void)load(g_sl.slEvaluateFeature, "slEvaluateFeature");
		(void)load(g_sl.slFreeResources, "slFreeResources");
	}

	const std::wstring    dir_w           = dir.wstring();
	const wchar_t*        plugin_paths[1] = {dir_w.c_str()};
	std::vector<uint32_t> features;
	if (load_sr) features.push_back(kFeatureDlss);
	if (load_fg) {
		features.push_back(kFeatureDlssG);
		features.push_back(kFeatureReflex);
		features.push_back(kFeaturePcl);
	}
	SlPreferences pref {};
	pref.pathsToPlugins    = plugin_paths;
	pref.numPathsToPlugins = 1;
	if (!Common::EnvRead::PerfLines() && !force_check) {
		pref.logLevel           = 1;
		pref.logMessageCallback = &SlLogCallback;
	} else {
		pref.logMessageCallback = &SlLogCallback;
		if (ParseBoolFlag(std::getenv("KYTY_DLSS_VERBOSE"))) {
			pref.logLevel = 2;
		}
	}
	pref.featuresToLoad    = features.data();
	pref.numFeaturesToLoad = static_cast<uint32_t>(features.size());
	pref.applicationId     = 231313132u;
	pref.renderAPI         = kRenderApiVulkan;

	const int32_t res = g_sl.slInit(&pref, kSdkVersion);
	if (res != 0) {
		std::fprintf(stderr, "STREAMLINE: slInit failed (result=%d)\n", res);
		FreeLibrary(g_sl.dll);
		g_sl.dll = nullptr;
		return false;
	}

	g_sl.req_inst_exts.clear();
	g_sl.req_dev_exts.clear();
	auto add_unique = [](std::vector<std::string>& dst, const char* name) {
		if (name == nullptr) return;
		for (const auto& e: dst) {
			if (e == name) return;
		}
		dst.emplace_back(name);
	};
	std::vector<uint32_t> req_feats;
	if (load_sr) req_feats.push_back(kFeatureDlss);
	if (load_fg) {
		req_feats.push_back(kFeatureDlssG);
		req_feats.push_back(kFeatureReflex);
	}
	for (uint32_t feat: req_feats) {
		SlFeatureRequirements req {};
		if (g_sl.slGetFeatureRequirements(feat, &req) == 0) {
			for (uint32_t i = 0; i < req.vkNumInstanceExtensions && req.vkInstanceExtensions != nullptr; ++i) {
				add_unique(g_sl.req_inst_exts, req.vkInstanceExtensions[i]);
			}
			for (uint32_t i = 0; i < req.vkNumDeviceExtensions && req.vkDeviceExtensions != nullptr; ++i) {
				add_unique(g_sl.req_dev_exts, req.vkDeviceExtensions[i]);
			}
		}
	}

	g_sl.fg_loaded        = load_fg;
	g_sl.sr_loaded        = load_sr && (g_sl.slEvaluateFeature != nullptr);
	g_sl.target_mult      = TargetMultiplier();
	g_sl.sr_mode          = ParseSrMode(std::getenv("KYTY_DLSS_SR_MODE"), std::getenv("KYTY_DLSS_QUALITY"));
	g_sl.reflex_sleep_opt = ParseBoolFlag(std::getenv("KYTY_STREAMLINE_REFLEX_SLEEP"));
	g_sl.initialized.store(true, std::memory_order_release);
	get_instance_proc_addr = sl_vk_get_inst;

	std::fprintf(stderr,
	             "STREAMLINE: v2.14.16 initialized from '%s' (fg=%d[%ux] sr=%d[%s] reflex_sleep=%d inst_exts=%zu dev_exts=%zu)\n",
	             g_sl.resolved_dir.c_str(), g_sl.fg_loaded ? 1 : 0, g_sl.target_mult,
	             g_sl.sr_loaded ? 1 : 0, SrModeToString(g_sl.sr_mode),
	             g_sl.reflex_sleep_opt ? 1 : 0,
	             g_sl.req_inst_exts.size(), g_sl.req_dev_exts.size());
	std::fflush(stderr);
	return true;
#endif
}

void AppendInstanceExtensions(std::vector<const char*>&                   required,
                              const std::vector<vk::ExtensionProperties>& available) {
	if (!IsInitialized()) return;
	for (const auto& ext: g_sl.req_inst_exts) {
		if (!HasExt(required, ext.c_str()) && IsExtAvailable(available, ext.c_str())) {
			required.push_back(ext.c_str());
		}
	}
}

void AppendDeviceExtensions(std::vector<const char*>&                   required,
                            const std::vector<vk::ExtensionProperties>& available) {
	if (!IsInitialized()) return;
	for (const auto& ext: g_sl.req_dev_exts) {
		if (!HasExt(required, ext.c_str()) && IsExtAvailable(available, ext.c_str())) {
			required.push_back(ext.c_str());
		}
	}
}

bool OnDeviceCreated(GraphicContext& ctx) {
	if (!IsInitialized() || ctx.physical_device == nullptr || ctx.device == nullptr) return false;

	SlAdapterInfo adapter {};
	adapter.vkPhysicalDevice = static_cast<VkPhysicalDevice>(ctx.physical_device);
	g_sl.gfx_ctx             = &ctx;

	if (g_sl.fg_loaded) {
		const int32_t sup = g_sl.slIsFeatureSupported(kFeatureDlssG, &adapter);
		if (sup != 0) {
			std::fprintf(stderr, "DLSS_FG: kFeatureDLSS_G not supported on '%s' (sl::Result=%d; check RTX 40/50 + HAGS ON)\n",
			             ctx.physical_device_properties.deviceName.data(), sup);
		} else {
			void* fn_set   = nullptr;
			void* fn_get   = nullptr;
			void* fn_rfx   = nullptr;
			void* fn_sleep = nullptr;
			void* fn_pcl   = nullptr;
			if (g_sl.slGetFeatureFunction(kFeatureDlssG, "slDLSSGSetOptions", &fn_set) == 0 &&
			    g_sl.slGetFeatureFunction(kFeatureDlssG, "slDLSSGGetState", &fn_get) == 0 &&
			    fn_set != nullptr && fn_get != nullptr) {
				g_sl.slDLSSGSetOptions = reinterpret_cast<PfnSlDlssgSetOptions>(fn_set);
				g_sl.slDLSSGGetState   = reinterpret_cast<PfnSlDlssgGetState>(fn_get);
				if (g_sl.slGetFeatureFunction(kFeaturePcl, "slPCLSetMarker", &fn_pcl) == 0 && fn_pcl != nullptr) {
					g_sl.slPCLSetMarker = reinterpret_cast<PfnSlPclSetMarker>(fn_pcl);
				}
				if (g_sl.slGetFeatureFunction(kFeatureReflex, "slReflexSetOptions", &fn_rfx) == 0 && fn_rfx != nullptr) {
					g_sl.slReflexSetOptions = reinterpret_cast<PfnSlReflexSetOptions>(fn_rfx);
					g_sl.sl_reflex_mode     = ParseReflexMode(std::getenv("KYTY_NVIDIA_REFLEX"), true);
					SlReflexOptions ropt {};
					ropt.mode = g_sl.sl_reflex_mode;
					(void)g_sl.slReflexSetOptions(&ropt);
				}
				if (g_sl.reflex_sleep_opt &&
				    g_sl.slGetFeatureFunction(kFeatureReflex, "slReflexSleep", &fn_sleep) == 0 &&
				    fn_sleep != nullptr) {
					g_sl.slReflexSleep = reinterpret_cast<PfnSlReflexSleep>(fn_sleep);
				}
				g_sl.max_gen     = 5u;
				g_sl.target_mult = std::clamp(g_sl.target_mult, 2u, 4u);
				g_sl.active.store(true, std::memory_order_release);
				std::fprintf(stderr,
				             "DLSS_FG: active on '%s' (target=%ux, gen=%u, reflex=%s, pcl=%d, sleep=%d)\n",
				             ctx.physical_device_properties.deviceName.data(), g_sl.target_mult,
				             g_sl.target_mult - 1u, ReflexModeToString(g_sl.sl_reflex_mode),
				             g_sl.slPCLSetMarker != nullptr ? 1 : 0,
				             g_sl.slReflexSleep != nullptr ? 1 : 0);
			} else {
				std::fprintf(stderr, "DLSS_FG: failed to resolve slDLSSGSetOptions / slDLSSGGetState\n");
			}
		}
	}

	if (g_sl.sr_loaded) {
		const int32_t sup = g_sl.slIsFeatureSupported(kFeatureDlss, &adapter);
		if (sup != 0) {
			std::fprintf(stderr, "STREAMLINE_SR: kFeatureDLSS not supported on '%s' (sl::Result=%d)\n",
			             ctx.physical_device_properties.deviceName.data(), sup);
		} else {
			void* fn_set = nullptr;
			if (g_sl.slGetFeatureFunction(kFeatureDlss, "slDLSSSetOptions", &fn_set) == 0 && fn_set != nullptr) {
				g_sl.slDLSSSetOptions = reinterpret_cast<PfnSlDlssSetOptions>(fn_set);
				g_sl.sr_active.store(true, std::memory_order_release);
				std::fprintf(stderr, "STREAMLINE_SR: active on '%s' (mode=%s, preset=%u)\n",
				             ctx.physical_device_properties.deviceName.data(),
				             SrModeToString(g_sl.sr_mode),
				             ParseSrPreset(std::getenv("KYTY_DLSS_SR_PRESET")));
			} else {
				std::fprintf(stderr, "STREAMLINE_SR: failed to resolve slDLSSSetOptions\n");
			}
		}
	}
	std::fflush(stderr);
	return Active();
}

void NoteFsr3PrepareInputs(vk::CommandBuffer cmd, const SceneAttachment& depth,
                           const SceneAttachment& mvec, const SceneAttachment& color_in,
                           const Fsr3Constants& cb) {
	if (!Active()) return;
	SceneAttachment rec_d = depth;
	SceneAttachment rec_m = mvec;
	if (FgActive()) {
		const uint32_t slot = g_sl.snap_cursor++ % State::kSnapSlots;
		const uint32_t cw   = cb.valid ? cb.render_w : 0u;
		const uint32_t ch   = cb.valid ? cb.render_h : 0u;
		SnapshotPairToPrivate(cmd, depth, g_sl.snap_depth[slot], rec_d, mvec, g_sl.snap_mvec[slot], rec_m, cw, ch);
	}
	std::scoped_lock lock(g_sl.inputs_mutex);
	if (rec_d.image != nullptr && rec_d.view != nullptr) g_sl.last_depth = rec_d;
	if (rec_m.image != nullptr && rec_m.view != nullptr) g_sl.last_mvec = rec_m;
	if (color_in.image != nullptr && color_in.view != nullptr) g_sl.last_color_in = color_in;
	if (cb.valid) g_sl.last_fsr3 = cb;
	g_sl.fsr3_fresh    = true;
	g_sl.sr_prep_fresh = true;
}

bool TryEvaluateDlssSr(vk::CommandBuffer cmd, const SceneAttachment& color_out,
                       const SceneAttachment& color_in_fallback, const SceneAttachment& exposure,
                       const Fsr3Constants* cb_override) {
	if (!SrActive() || cmd == nullptr || g_sl.slEvaluateFeature == nullptr ||
	    g_sl.slDLSSSetOptions == nullptr || g_sl.slGetNewFrameToken == nullptr) {
		return false;
	}

	SceneAttachment depth {};
	SceneAttachment mvec {};
	SceneAttachment color_in {};
	Fsr3Constants   cb {};
	bool            prep_fresh = false;
	{
		std::scoped_lock lock(g_sl.inputs_mutex);
		prep_fresh         = g_sl.sr_prep_fresh;
		g_sl.sr_prep_fresh = false;
		depth              = g_sl.last_depth;
		mvec               = g_sl.last_mvec;
		color_in           = g_sl.last_color_in;
		cb                 = g_sl.last_fsr3;
	}
	if (!prep_fresh) return false;
	if (color_in.image == nullptr || color_in.view == nullptr) color_in = color_in_fallback;
	if (cb_override != nullptr && cb_override->valid) cb = *cb_override;
	if (!cb.valid || cb.render_w == 0u || cb.render_h == 0u || cb.upscale_w == 0u || cb.upscale_h == 0u ||
	    depth.image == nullptr || depth.view == nullptr || mvec.image == nullptr || mvec.view == nullptr ||
	    color_in.image == nullptr || color_in.view == nullptr ||
	    color_out.image == nullptr || color_out.view == nullptr) {
		return false;
	}

	const uint32_t ren_w = std::min(cb.render_w, color_in.width);
	const uint32_t ren_h = std::min(cb.render_h, color_in.height);
	const uint32_t out_w = std::min(cb.upscale_w, color_out.width);
	const uint32_t out_h = std::min(cb.upscale_h, color_out.height);
	if (ren_w == 0u || ren_h == 0u || out_w == 0u || out_h == 0u) return false;

	const uint32_t mode = MatchSrModeForRatio(ren_w, ren_h, out_w, out_h);
	if (mode != g_sl.sr_mode && !g_sl.sr_logged_dlaa_drs) {
		g_sl.sr_logged_dlaa_drs = true;
		const float scale       = static_cast<float>(ren_w) / static_cast<float>(out_w);
		std::fprintf(stderr, "STREAMLINE_SR: render=%ux%u upscale=%ux%u (%.0f%%); matched mode %s -> %s\n",
		             ren_w, ren_h, out_w, out_h, scale * 100.0f,
		             SrModeToString(g_sl.sr_mode), SrModeToString(mode));
	}

	static const uint32_t sr_preset = ParseSrPreset(std::getenv("KYTY_DLSS_SR_PRESET"));
	SlViewportHandle      vp {};
	SlDlssOptions         opts {};
	opts.mode                   = mode;
	opts.outputWidth            = out_w;
	opts.outputHeight           = out_h;
	opts.colorBuffersHDR        = IsHdrColorVkFormat(color_in.format) ? kSlTrue : kSlFalse;
	opts.dlaaPreset             = sr_preset;
	opts.qualityPreset          = sr_preset;
	opts.balancedPreset         = sr_preset;
	opts.performancePreset      = sr_preset;
	opts.ultraPerformancePreset = sr_preset;
	opts.useAutoExposure        = (exposure.image == nullptr || exposure.view == nullptr) ? kSlTrue : kSlFalse;

	struct DlssSrEvalPacket {
		VkCommandBuffer              cmd       = VK_NULL_HANDLE;
		void*                        token     = nullptr;
		uint32_t                     tag_count = 0u;
		std::array<SlResource, 5>    resources {};
		std::array<SlResourceTag, 5> tags {};
	};
	auto run_eval = [](const void* blob) {
		const auto&                  pkt = *static_cast<const DlssSrEvalPacket*>(blob);
		SlViewportHandle             vp_local {};
		std::array<SlResource, 5>    res  = pkt.resources;
		std::array<SlResourceTag, 5> tags = pkt.tags;
		std::array<const SlBase*, 6> eval_inputs {};
		eval_inputs[0] = &vp_local.base;
		for (uint32_t i = 0; i < pkt.tag_count; ++i) {
			tags[i].resource    = &res[i];
			eval_inputs[1u + i] = &tags[i].base;
		}
		int32_t r = 0;
		{
			std::scoped_lock sl_lock(g_sl.sl_api_mutex);
			if (SrActive() && g_sl.slEvaluateFeature != nullptr) {
				r = g_sl.slEvaluateFeature(kFeatureDlss, pkt.token, eval_inputs.data(), 1u + pkt.tag_count, pkt.cmd);
			}
		}
		if (r != 0 && !g_sl.sr_logged_err) {
			g_sl.sr_logged_err = true;
			std::fprintf(stderr, "STREAMLINE_SR: slEvaluateFeature failed (res=%d)\n", r);
		}
	};

	// Drain CommandRecorder only on the rare output-resolution change, outside sl_api_mutex.
	if (g_sl.sr_opts_applied &&
	    (g_sl.last_sr_opts.outputWidth != opts.outputWidth || g_sl.last_sr_opts.outputHeight != opts.outputHeight)) {
		CommandRecorder::DrainBeforeDestroy();
	}

	uint32_t fidx  = 0u;
	void*    token = nullptr;
	{
		std::scoped_lock sl_lock(g_sl.sl_api_mutex);
		bool resized = false;
		if (!g_sl.sr_opts_applied || std::memcmp(&g_sl.last_sr_opts, &opts, sizeof(opts)) != 0) {
			if (g_sl.sr_opts_applied &&
			    (g_sl.last_sr_opts.outputWidth != opts.outputWidth ||
			     g_sl.last_sr_opts.outputHeight != opts.outputHeight)) {
				resized = true;
				if (g_sl.gfx_ctx != nullptr && g_sl.gfx_ctx->device != nullptr) {
					g_sl.gfx_ctx->queue_mutex.Lock();
					(void)g_sl.gfx_ctx->device.waitIdle();
					g_sl.gfx_ctx->queue_mutex.Unlock();
				}
				if (g_sl.slFreeResources != nullptr) {
					(void)g_sl.slFreeResources(kFeatureDlss, &vp);
				}
			}
			const int32_t opt_res = g_sl.slDLSSSetOptions(&vp, &opts);
			if (opt_res != 0) {
				if (!g_sl.sr_logged_err) {
					g_sl.sr_logged_err = true;
					std::fprintf(stderr,
					             "STREAMLINE_SR: slDLSSSetOptions failed (res=%d mode=%u out=%ux%u); falling back to FSR3\n",
					             opt_res, mode, out_w, out_h);
				}
				return false;
			}
			g_sl.last_sr_opts    = opts;
			g_sl.sr_opts_applied = true;
		}

		fidx = ++g_sl.frame_index;
		if (g_sl.slGetNewFrameToken(&token, &fidx) != 0 || token == nullptr) return false;
		if (FgActive()) {
			while (g_sl.sr_tokens.size() >= 4u) g_sl.sr_tokens.pop_front();
			g_sl.sr_tokens.push_back(token);
		}
		const bool reset = (g_sl.sr_evals == 0u) || resized || (cb.frame_index <= 1.0f) ||
		                   (g_sl.sr_last_eval_frame != 0u && (fidx - g_sl.sr_last_eval_frame) > 2u);
		const SlConstants consts = BuildSlConstants(cb, out_w, out_h, reset);
		(void)g_sl.slSetConstants(&consts, token, &vp);
	}

	DlssSrEvalPacket pkt {};
	pkt.cmd   = static_cast<VkCommandBuffer>(cmd);
	pkt.token = token;
	auto add_local = [&](const SceneAttachment& att, uint32_t buf_type, uint32_t ext_w, uint32_t ext_h) {
		if (att.image == nullptr || att.view == nullptr || att.width == 0u || att.height == 0u) return;
		auto& r        = pkt.resources[pkt.tag_count];
		r.type         = kResTex2d;
		r.native       = static_cast<VkImage>(att.image);
		r.view         = static_cast<VkImageView>(att.view);
		r.state        = static_cast<uint32_t>(att.layout != vk::ImageLayout::eUndefined
		                                           ? att.layout
		                                           : vk::ImageLayout::eGeneral);
		r.width        = att.width;
		r.height       = att.height;
		r.nativeFormat = static_cast<uint32_t>(att.format);
		r.mipLevels    = 1u;
		r.arrayLayers  = 1u;
		r.usage        = static_cast<uint32_t>(att.usage);
		auto& t        = pkt.tags[pkt.tag_count];
		t.resource     = nullptr;
		t.type         = buf_type;
		t.lifecycle    = kLifeValidEvaluate;
		t.extent       = {0u, 0u, std::min(ext_w, att.width), std::min(ext_h, att.height)};
		++pkt.tag_count;
	};
	add_local(color_in,  kBufScalingInputColor,  ren_w, ren_h);
	add_local(color_out, kBufScalingOutputColor, out_w, out_h);
	add_local(depth,     kBufDepth,              ren_w, ren_h);
	add_local(mvec,      kBufMotionVectors,      ren_w, ren_h);
	if (exposure.image != nullptr && exposure.view != nullptr) {
		add_local(exposure, kBufExposure, exposure.width, exposure.height);
	}

	constexpr vk::PipelineStageFlags kSrStages =
	    vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eFragmentShader |
	    vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eEarlyFragmentTests |
	    vk::PipelineStageFlagBits::eLateFragmentTests | vk::PipelineStageFlagBits::eTransfer;
	vk::MemoryBarrier pre_b {};
	pre_b.srcAccessMask = vk::AccessFlagBits::eMemoryWrite;
	pre_b.dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite;
	cmd.pipelineBarrier(kSrStages,
	                    vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eTransfer,
	                    {}, 1, &pre_b, 0, nullptr, 0, nullptr);

	if (void* out = CommandRecorder::ReserveCall(cmd, sizeof(DlssSrEvalPacket)); out != nullptr) {
		std::memcpy(out, &pkt, sizeof(DlssSrEvalPacket));
		CommandRecorder::CommitCall(run_eval);
	} else {
		run_eval(&pkt);
	}

	vk::MemoryBarrier post_b {};
	post_b.srcAccessMask = vk::AccessFlagBits::eMemoryWrite;
	post_b.dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite;
	cmd.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eTransfer,
	                    kSrStages, {}, 1, &post_b, 0, nullptr, 0, nullptr);

	g_sl.sr_last_eval_frame = fidx;
	{
		std::scoped_lock lock(g_sl.inputs_mutex);
		++g_sl.sr_evals;
	}
	if (!g_sl.sr_logged_inputs) {
		g_sl.sr_logged_inputs = true;
		std::fprintf(stderr,
		             "STREAMLINE_SR inputs: render=%ux%u upscale=%ux%u col_in=%ux%u(fmt=%u,lay=%u) "
		             "col_out=%ux%u(fmt=%u,lay=%u) dep=%ux%u(fmt=%u) mv=%ux%u(fmt=%u) exp=%d "
		             "jitter=(%.3f,%.3f) mv_scale=(%.5f,%.5f) mode=%s preset=%u\n",
		             ren_w, ren_h, out_w, out_h,
		             color_in.width, color_in.height, static_cast<uint32_t>(color_in.format),
		             static_cast<uint32_t>(color_in.layout),
		             color_out.width, color_out.height, static_cast<uint32_t>(color_out.format),
		             static_cast<uint32_t>(color_out.layout),
		             depth.width, depth.height, static_cast<uint32_t>(depth.format),
		             mvec.width, mvec.height, static_cast<uint32_t>(mvec.format),
		             (exposure.image != nullptr) ? 1 : 0,
		             cb.jitter[0], cb.jitter[1], cb.mvec_scale[0], cb.mvec_scale[1],
		             SrModeToString(mode), sr_preset);
	}
	return true;
}

void OnBeforeAcquire() {
	if (!FgActive() || g_sl.slGetNewFrameToken == nullptr) return;
	std::scoped_lock sl_lock(g_sl.sl_api_mutex);
	void*            token = nullptr;
	if (!g_sl.sr_tokens.empty()) {
		token = g_sl.sr_tokens.front();
	} else {
		uint32_t fidx = g_sl.frame_index + 1u;
		if (g_sl.slGetNewFrameToken(&token, &fidx) == 0 && token != nullptr) {
			g_sl.frame_index   = fidx;
			g_sl.acquire_token = token;
		}
	}
	if (g_sl.slReflexSleep != nullptr && token != nullptr) {
		(void)g_sl.slReflexSleep(token);
	}
	EmitPclMarkerLocked(kPclSimulationStart, token);
}

void TagFrameForPresent(vk::CommandBuffer /*cmd*/, const SceneAttachment& backbuffer,
                        vk::Extent2D swapchain_extent) {
	if (!FgActive() || g_sl.slGetNewFrameToken == nullptr || g_sl.slDLSSGSetOptions == nullptr) return;

	std::scoped_lock sl_lock(g_sl.sl_api_mutex);
	uint32_t         fidx            = g_sl.frame_index;
	void*            token           = nullptr;
	bool             reused_sr_token = false;
	if (!g_sl.sr_tokens.empty()) {
		token = g_sl.sr_tokens.front();
		g_sl.sr_tokens.pop_front();
		reused_sr_token    = true;
		g_sl.acquire_token = nullptr;
	} else if (g_sl.acquire_token != nullptr) {
		token              = g_sl.acquire_token;
		g_sl.acquire_token = nullptr;
	} else {
		fidx = ++g_sl.frame_index;
		if (g_sl.slGetNewFrameToken(&token, &fidx) != 0 || token == nullptr) return;
		EmitPclMarkerLocked(kPclSimulationStart, token);
	}
	g_sl.last_token = token;

	SceneAttachment depth {};
	SceneAttachment mvec {};
	Fsr3Constants   cb {};
	bool            fsr3_fresh = false;
	{
		std::scoped_lock lock(g_sl.inputs_mutex);
		depth           = g_sl.last_depth;
		mvec            = g_sl.last_mvec;
		cb              = g_sl.last_fsr3;
		fsr3_fresh      = g_sl.fsr3_fresh;
		g_sl.fsr3_fresh = false;
	}

	SlViewportHandle vp {};
	if (!reused_sr_token) {
		const SlConstants consts = BuildSlConstants(cb, swapchain_extent.width, swapchain_extent.height, fidx == 1u);
		(void)g_sl.slSetConstants(&consts, token, &vp);
	}

	// NOTE (ZM-C04): tag swapchain backbuffer directly; separate 4K HUD-less copy caused ErrorDeviceLost on 1440p.
	std::array<SlResource, 3>    resources {};
	std::array<SlResourceTag, 3> tags {};
	uint32_t                     tag_count = 0;
	auto add_tag = [&](const SceneAttachment& att, uint32_t buf_type, uint32_t ext_w = 0u, uint32_t ext_h = 0u) {
		if (att.image == nullptr || att.view == nullptr || att.width == 0 || att.height == 0) return;
		auto& r           = resources[tag_count];
		r.type            = kResTex2d;
		r.native          = static_cast<VkImage>(att.image);
		r.view            = static_cast<VkImageView>(att.view);
		r.state           = static_cast<uint32_t>(att.layout);
		r.width           = att.width;
		r.height          = att.height;
		r.nativeFormat    = static_cast<uint32_t>(att.format);
		r.mipLevels       = 1;
		r.arrayLayers     = 1;
		r.usage           = static_cast<uint32_t>(att.usage);
		const uint32_t ew = (ext_w > 0u && ext_w < att.width) ? ext_w : att.width;
		const uint32_t eh = (ext_h > 0u && ext_h < att.height) ? ext_h : att.height;
		auto& t           = tags[tag_count];
		t.resource        = &r;
		t.type            = buf_type;
		t.lifecycle       = kLifeValidPresent;
		t.extent          = {0, 0, ew, eh};
		++tag_count;
	};
	const uint32_t drs_w = cb.valid ? cb.render_w : 0u;
	const uint32_t drs_h = cb.valid ? cb.render_h : 0u;
	add_tag(backbuffer, kBufBackbuffer);
	add_tag(depth, kBufDepth, drs_w, drs_h);
	add_tag(mvec, kBufMotionVectors, drs_w, drs_h);

	if (!g_sl.logged_inputs && (depth.image != nullptr || mvec.image != nullptr)) {
		g_sl.logged_inputs = true;
		std::fprintf(stderr,
		             "DLSS_FG inputs: depth=%ux%u(fmt=%u) mvec=%ux%u(fmt=%u) drs=%ux%u backbuffer=%ux%u(fmt=%u) pcl=%d\n",
		             depth.width, depth.height, static_cast<uint32_t>(depth.format),
		             mvec.width, mvec.height, static_cast<uint32_t>(mvec.format),
		             drs_w, drs_h,
		             backbuffer.width, backbuffer.height, static_cast<uint32_t>(backbuffer.format),
		             g_sl.slPCLSetMarker != nullptr ? 1 : 0);
	}
	if (tag_count > 0) {
		(void)g_sl.slSetTagForFrame(token, &vp, tags.data(), tag_count, nullptr);
	}

	if (fsr3_fresh) {
		g_sl.fsr3_stale_frames = 0u;
		g_sl.fg_ever_ready     = true;
	} else if (g_sl.fg_ever_ready) {
		++g_sl.fsr3_stale_frames;
	}
	SlDlssgOptions opts {};
	const bool fg_ready = (swapchain_extent.width > 0u && swapchain_extent.height > 0u &&
	                       depth.image != nullptr && mvec.image != nullptr &&
	                       g_sl.fg_ever_ready && g_sl.fsr3_stale_frames <= 30u);
	opts.mode                = fg_ready ? kDlssgOn : kDlssgOff;
	opts.numFramesToGenerate = std::clamp(g_sl.target_mult - 1u, 1u, g_sl.max_gen);
	opts.colorWidth          = swapchain_extent.width;
	opts.colorHeight         = swapchain_extent.height;
	if (depth.width > 0 && depth.height > 0) {
		opts.mvecDepthWidth    = depth.width;
		opts.mvecDepthHeight   = depth.height;
		opts.depthBufferFormat = static_cast<uint32_t>(depth.format);
	}
	if (mvec.format != vk::Format::eUndefined) {
		opts.mvecBufferFormat = static_cast<uint32_t>(mvec.format);
	}
	if (backbuffer.format != vk::Format::eUndefined) {
		opts.colorBufferFormat   = static_cast<uint32_t>(backbuffer.format);
		opts.hudLessBufferFormat = 0u;
	}
	if (!g_sl.opts_applied || std::memcmp(&g_sl.last_opts, &opts, sizeof(opts)) != 0) {
		g_sl.last_opts    = opts;
		g_sl.opts_applied = true;
		(void)g_sl.slDLSSGSetOptions(&vp, &opts);
	}
	EmitPclMarkerLocked(kPclSimulationEnd, token);
}

void OnBeforeSubmit() {
	if (!FgActive()) return;
	std::scoped_lock sl_lock(g_sl.sl_api_mutex);
	EmitPclMarkerLocked(kPclRenderSubmitStart, g_sl.last_token);
}

void OnAfterSubmit() {
	if (!FgActive()) return;
	std::scoped_lock sl_lock(g_sl.sl_api_mutex);
	EmitPclMarkerLocked(kPclRenderSubmitEnd, g_sl.last_token);
}

void OnBeforePresent() {
	if (!FgActive()) return;
	std::scoped_lock sl_lock(g_sl.sl_api_mutex);
	EmitPclMarkerLocked(kPclPresentStart, g_sl.last_token);
}

void OnAfterPresent() {
	if (!FgActive() || g_sl.slDLSSGGetState == nullptr) return;
	std::scoped_lock sl_lock(g_sl.sl_api_mutex);
	EmitPclMarkerLocked(kPclPresentEnd, g_sl.last_token);

	SlViewportHandle vp {};
	SlDlssgOptions   opts = g_sl.opts_applied ? g_sl.last_opts : SlDlssgOptions {};
	if (!g_sl.opts_applied) {
		opts.mode                = kDlssgOn;
		opts.numFramesToGenerate = std::clamp(g_sl.target_mult - 1u, 1u, g_sl.max_gen);
	}
	SlDlssgState st {};
	if (g_sl.slDLSSGGetState(&vp, &st, &opts) == 0) {
		if (!g_sl.queried_max_gen && st.numFramesToGenerateMax > 0u) {
			g_sl.queried_max_gen = true;
			g_sl.max_gen         = st.numFramesToGenerateMax;
			g_sl.target_mult     = std::clamp(g_sl.target_mult, 2u, g_sl.max_gen + 1u);
		}
		const uint32_t pres = std::max(1u, st.numFramesActuallyPresented);
		g_sl.total_presented += pres;
		double     updated_fps = -1.0;
		const auto now         = std::chrono::steady_clock::now();
		if (g_sl.fps_win_start == std::chrono::steady_clock::time_point {}) {
			g_sl.fps_win_start     = now;
			g_sl.fps_win_presented = g_sl.total_presented;
		} else {
			const double sec = std::chrono::duration<double>(now - g_sl.fps_win_start).count();
			if (sec >= 0.5) {
				updated_fps            = static_cast<double>(g_sl.total_presented - g_sl.fps_win_presented) / sec;
				g_sl.fps_win_start     = now;
				g_sl.fps_win_presented = g_sl.total_presented;
			}
		}
		{
			std::scoped_lock lock(g_sl.inputs_mutex);
			if (updated_fps >= 0.0) g_sl.measured_fg_fps = updated_fps;
			g_sl.presented_last = pres;
			g_sl.dlssg_status   = st.status;
		}
		if (Common::EnvRead::PerfLines() && (g_sl.frame_index % 120u) == 0u) {
			std::fprintf(stderr,
			             "DLSS_FG status: app_frames=%u presented_last=%u total_presented=%llu mult=%ux status=%u\n",
			             g_sl.frame_index, pres,
			             static_cast<unsigned long long>(g_sl.total_presented),
			             g_sl.target_mult, st.status);
		}
	}
}

void ShutdownBeforeSwapchain() {
	if (!IsInitialized()) return;
	CommandRecorder::DrainBeforeDestroy();
	std::scoped_lock sl_lock(g_sl.sl_api_mutex);
	if (FgActive() && g_sl.frame_index > 0u && g_sl.slDLSSGSetOptions != nullptr) {
		SlViewportHandle vp {};
		SlDlssgOptions   off {};
		off.mode = kDlssgOff;
		(void)g_sl.slDLSSGSetOptions(&vp, &off);
	}
	if (g_sl.gfx_ctx != nullptr && g_sl.gfx_ctx->device != nullptr) {
		g_sl.gfx_ctx->queue_mutex.Lock();
		(void)g_sl.gfx_ctx->device.waitIdle();
		g_sl.gfx_ctx->queue_mutex.Unlock();
		for (auto& snap: g_sl.snap_depth) {
			if (snap.view != nullptr) {
				g_sl.gfx_ctx->device.destroyImageView(snap.view, nullptr);
				snap.view = nullptr;
			}
			if (snap.img.image != nullptr) {
				g_sl.gfx_ctx->DestroyImageNow(snap.img);
			}
		}
		for (auto& snap: g_sl.snap_mvec) {
			if (snap.view != nullptr) {
				g_sl.gfx_ctx->device.destroyImageView(snap.view, nullptr);
				snap.view = nullptr;
			}
			if (snap.img.image != nullptr) {
				g_sl.gfx_ctx->DestroyImageNow(snap.img);
			}
		}
		if (SrActive() && g_sl.sr_opts_applied && g_sl.slFreeResources != nullptr) {
			SlViewportHandle vp {};
			(void)g_sl.slFreeResources(kFeatureDlss, &vp);
		}
	}
	g_sl.active.store(false, std::memory_order_release);
	g_sl.sr_active.store(false, std::memory_order_release);
	g_sl.sr_opts_applied = false;
	g_sl.last_token      = nullptr;
	g_sl.acquire_token   = nullptr;
	g_sl.sr_tokens.clear();
}

void ShutdownAfterDevice() {
	if (g_sl.initialized.load(std::memory_order_acquire) && g_sl.slShutdown != nullptr) {
		(void)g_sl.slShutdown();
	}
	g_sl.initialized.store(false, std::memory_order_release);
}

int RunSelfCheck() {
#if !defined(_WIN32)
	std::printf("DLSS_CHECK: Windows only\n");
	return 1;
#else
	PFN_vkGetInstanceProcAddr gipa = nullptr;
	if (!InitBeforeVulkan(gipa, true) || gipa == nullptr) {
		std::printf("DLSS_CHECK: FAILED (Streamline init failed; set KYTY_STREAMLINE_DIR and check stderr)\n");
		return 1;
	}
	VULKAN_HPP_DEFAULT_DISPATCHER.init(gipa);
	const auto               avail_inst = vk::enumerateInstanceExtensionProperties().value;
	std::vector<const char*> inst_exts;
	AppendInstanceExtensions(inst_exts, avail_inst);
	vk::ApplicationInfo app {};
	app.pApplicationName   = "KytyDlssCheck";
	app.applicationVersion = 1;
	app.pEngineName        = "Kyty";
	app.engineVersion      = 1;
	app.apiVersion         = VK_API_VERSION_1_3;
	vk::InstanceCreateInfo ici {};
	ici.pApplicationInfo        = &app;
	ici.enabledExtensionCount   = static_cast<uint32_t>(inst_exts.size());
	ici.ppEnabledExtensionNames = inst_exts.data();
	vk::Instance inst {};
	if (vk::createInstance(&ici, nullptr, &inst) != vk::Result::eSuccess) {
		std::printf("DLSS_CHECK: FAILED (vkCreateInstance)\n");
		ShutdownAfterDevice();
		return 1;
	}
	VULKAN_HPP_DEFAULT_DISPATCHER.init(inst);
	const auto         gpus = inst.enumeratePhysicalDevices().value;
	vk::PhysicalDevice picked {};
	for (auto g: gpus) {
		if (g.getProperties().vendorID == 0x10DEu) {
			picked = g;
			break;
		}
	}
	if (picked == nullptr && !gpus.empty()) picked = gpus[0];
	if (picked == nullptr) {
		std::printf("DLSS_CHECK: FAILED (no Vulkan GPU)\n");
		inst.destroy();
		ShutdownAfterDevice();
		return 1;
	}
	const auto               props     = picked.getProperties();
	const auto               avail_dev = picked.enumerateDeviceExtensionProperties().value;
	std::vector<const char*> dev_exts;
	AppendDeviceExtensions(dev_exts, avail_dev);
	const float               prio = 1.0f;
	vk::DeviceQueueCreateInfo qci {};
	qci.queueFamilyIndex = 0;
	qci.queueCount       = 1;
	qci.pQueuePriorities = &prio;
	vk::PhysicalDeviceVulkan12Features f12 {};
	f12.timelineSemaphore   = VK_TRUE;
	f12.bufferDeviceAddress = VK_TRUE;
	vk::PhysicalDeviceVulkan13Features f13 {};
	f13.synchronization2    = VK_TRUE;
	f13.dynamicRendering    = VK_TRUE;
	f12.pNext               = &f13;
	vk::DeviceCreateInfo dci {};
	dci.pNext                   = &f12;
	dci.queueCreateInfoCount    = 1;
	dci.pQueueCreateInfos       = &qci;
	dci.enabledExtensionCount   = static_cast<uint32_t>(dev_exts.size());
	dci.ppEnabledExtensionNames = dev_exts.data();
	vk::Device dev {};
	if (picked.createDevice(&dci, nullptr, &dev) != vk::Result::eSuccess) {
		std::printf("DLSS_CHECK: FAILED (vkCreateDevice)\n");
		inst.destroy();
		ShutdownAfterDevice();
		return 1;
	}
	VULKAN_HPP_DEFAULT_DISPATCHER.init(dev);
	SlAdapterInfo adapter {};
	adapter.vkPhysicalDevice = static_cast<VkPhysicalDevice>(picked);
	const int32_t fg_sup     = g_sl.slIsFeatureSupported(kFeatureDlssG, &adapter);
	const int32_t sr_sup     = g_sl.sr_loaded ? g_sl.slIsFeatureSupported(kFeatureDlss, &adapter) : -1;
	std::printf("DLSS_CHECK: dir='%s' gpu='%s' dlss_fg=%s(res=%d) dlss_sr=%s(res=%d,loaded=%d)\n",
	            g_sl.resolved_dir.c_str(), props.deviceName.data(),
	            fg_sup == 0 ? "SUPPORTED" : "UNSUPPORTED", fg_sup,
	            sr_sup == 0 ? "SUPPORTED" : (g_sl.sr_loaded ? "UNSUPPORTED" : "NOT_LOADED"),
	            sr_sup, g_sl.sr_loaded ? 1 : 0);
	ShutdownAfterDevice();
	dev.destroy();
	inst.destroy();
	return (fg_sup == 0) ? 0 : 1;
#endif
}

} // namespace Libs::Graphics::StreamlineDlss
