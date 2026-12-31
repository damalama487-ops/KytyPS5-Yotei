// Modified 2026-12-20: M01 carry flip_id with Presenter::Frame for exact present attribution (GPL-2.0-only).
#include "common/slowFrame.h" // KYTY_TRACE_SLOW_FRAMES (diagnostic)
#include "common/r3Diagnostics.h"
#include "common/adoptEventGuard.h"
#include "common/assert.h"
#include "common/common.h"
#include "common/debugCounters.h"
#include "common/emulatorConfig.h"
#include "common/envRead.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "common/startupTrace.h"
#include <optional>
#include "common/threads.h"
#include "gpu_blit_shaders/gpu_blit_fs_triangle_spv.h"
#include "gpu_blit_shaders/gpu_video_out_overlay_spv.h"
#include "graphics/host_gpu/renderer/commandRecorder.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/host_gpu/renderer/debugSample.h"
#include "graphics/host_gpu/renderer/gpuTimer.h"
#include "graphics/host_gpu/renderer/scaleChainTrace.h"
#include "graphics/host_gpu/renderer/syncTimeline.h"
#include "graphics/host_gpu/renderer/waitBreakdown.h"
#include "graphics/presentation/frameReadiness.h"
#include "graphics/presentation/openxrHeadset.h"
#include "graphics/presentation/performanceOverlay.h"
#include "graphics/presentation/presenter.h"
#include "graphics/presentation/renderDoc.h"
#include "graphics/presentation/streamlineDlss.h"
#include "graphics/presentation/systemOverlay.h"
#include "graphics/presentation/videoOut.h"
#include "graphics/presentation/window/windowInternal.h"

#include "kernel/memory.h"
#include "graphics/host_gpu/queueLockSite.h"
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h> // IWYU pragma: keep
#endif
#include <cstring>
#include <cstdio>
#include <chrono>
#include <cstdlib>
#include <string>
#include <atomic>
#include <algorithm>
#include <array>
#include <atomic>
#include <limits>
#include <memory>
#include <vector>
#include <vulkan/vk_platform.h>

// IWYU pragma: no_include <intrin.h>

#include "common/gateLight.h"
namespace Libs::Graphics {

static void TraceFrameTime(uint32_t frame); // KYTY_TRACE_FRAMETIME, defined below

static bool PresentUnlockRenderEnabled() noexcept {
	static const bool on = [] {
		const char* v = std::getenv("KYTY_PERF_PRESENT_UNLOCK_RENDER");
		const bool  enabled = v != nullptr && v[0] == '1';
		if (enabled) {
			std::fprintf(stderr, "PERF_PRESENT_UNLOCK_RENDER enabled=1\n");
			std::fflush(stderr);
		}
		return enabled;
	}();
	return on;
}

struct Presenter::Frame {
	VulkanImage   image;
	vk::ImageView view          = nullptr;
	uint64_t      present_tick  = 0;
	uint64_t      producer_tick = 0;
	uint64_t      flip_id       = 0;
	bool          busy         = false;
	bool          hdr          = false;
	bool          blank        = false;

	void Configure(GraphicContext& graphics, vk::Extent2D extent, vk::Format format);
	void Transit(vk::CommandBuffer command, vk::ImageLayout layout, vk::AccessFlags2 access);
	void CopyFrom(CommandBuffer& command, Image& source);
	void Clear(CommandBuffer& command, const vk::ClearColorValue& color);
};

class FramePool final {
public:
	FramePool(WindowContext& window, CommandScheduler& scheduler)
	    : m_window(window), m_scheduler(scheduler) {}
	~FramePool() {
		m_scheduler.Wait(m_scheduler.CurrentTick() - 1);
		for (auto& frame: m_frames) {
			m_window.graphic_ctx.device.destroyImageView(frame->view, nullptr);
			if (frame->image.image != nullptr) {
				m_window.graphic_ctx.DeleteImage(frame->image);
			}
		}
	}
	KYTY_CLASS_NO_COPY(FramePool);

	void Initialize(uint32_t count, vk::Format format) {
		if (count == 0 || format == vk::Format::eUndefined) {
			EXIT("prepared-frame pool requires at least one frame\n");
		}
		Common::LockGuard lock(m_mutex);
		if (!m_frames.empty()) {
			EXIT("prepared-frame pool was initialized twice\n");
		}
		m_format = format;
		m_frames.reserve(count);
		m_free.reserve(count);
		for (uint32_t i = 0; i < count; i++) {
			auto frame = std::make_unique<Presenter::Frame>();
			m_free.push_back(frame.get());
			m_frames.push_back(std::move(frame));
		}
	}

	void SetFormat(vk::Format format) {
		if (format == vk::Format::eUndefined) {
			EXIT("prepared-frame pool requires a presentation format\n");
		}
		Common::LockGuard lock(m_mutex);
		m_format = format;
	}

	vk::Format GetFormat() {
		Common::LockGuard lock(m_mutex);
		if (m_format == vk::Format::eUndefined) {
			EXIT("prepared-frame pool has no presentation format\n");
		}
		return m_format;
	}

	Presenter::Frame* Acquire(vk::Extent2D extent, vk::Format format) {
		m_mutex.Lock();
		if (m_frames.empty()) {
			EXIT("prepared-frame pool was used before swapchain initialization\n");
		}
		// A synchronized flip may need more frames than the swapchain has images.
		// Queue capacity bounds growth; waiting here can prevent its master from recording.
		if (m_free.empty()) {
			auto frame = std::make_unique<Presenter::Frame>();
			m_free.push_back(frame.get());
			m_frames.push_back(std::move(frame));
		}
		const auto compatible = std::ranges::find_if(m_free, [&](const auto* frame) {
			return frame->image.extent.width == extent.width &&
			       frame->image.extent.height == extent.height && frame->image.format == format;
		});
		auto*      frame      = compatible == m_free.end() ? m_free.back() : *compatible;
		if (compatible != m_free.end()) {
			*compatible = m_free.back();
		}
		m_free.pop_back();
		if (frame->busy) {
			EXIT("prepared-frame pool returned an invalid frame\n");
		}
		frame->busy = true;
		m_mutex.Unlock();

		WaitBreakdown::Scope wb_scope(WaitBreakdown::Site::Swapchain);
		m_scheduler.Wait(frame->present_tick);
		return frame;
	}

	void ValidateForPresent(Presenter::Frame* frame) {
		Common::LockGuard lock(m_mutex);
		if (frame == nullptr || !frame->busy) {
			EXIT("prepared frame has invalid presentation ownership\n");
		}
	}

	void Release(Presenter::Frame* frame) {
		if (frame == nullptr) {
			EXIT("cannot release a null prepared frame\n");
		}
		Common::LockGuard lock(m_mutex);
		if (!frame->busy) {
			EXIT("prepared frame was released twice\n");
		}
		frame->busy = false;
		m_free.push_back(frame);
	}

private:
	WindowContext&                                 m_window;
	CommandScheduler&                              m_scheduler;
	Common::Mutex                                  m_mutex;
	std::vector<std::unique_ptr<Presenter::Frame>> m_frames;
	std::vector<Presenter::Frame*>                 m_free;
	vk::Format                                     m_format = vk::Format::eUndefined;
};

void Presenter::Frame::Configure(GraphicContext& graphics, vk::Extent2D extent, vk::Format format) {
	if (extent.width == 0 || extent.height == 0 || format == vk::Format::eUndefined) {
		EXIT("unsupported prepared frame, extent=%ux%u format=%d\n", extent.width, extent.height,
		     static_cast<int>(format));
	}
	auto&      dst        = image;
	const bool compatible = dst.image != nullptr && dst.extent.width == extent.width &&
	                        dst.extent.height == extent.height && dst.format == format;
	if (compatible) {
		return;
	}

	const auto features = graphics.GetFormatProperties(format).optimalTilingFeatures;
	const auto required =
	    vk::FormatFeatureFlagBits::eBlitSrc | vk::FormatFeatureFlagBits::eSampledImageFilterLinear |
	    vk::FormatFeatureFlagBits::eSampledImage | vk::FormatFeatureFlagBits::eTransferSrc |
	    vk::FormatFeatureFlagBits::eTransferDst;
	if ((features & required) != required) {
		EXIT("prepared presentation format lacks optimal blit support: format=%d features=0x%x\n",
		     static_cast<int>(format), static_cast<vk::FormatFeatureFlags::MaskType>(features));
	}

	if (dst.image != nullptr) {
		graphics.device.destroyImageView(view, nullptr);
		view = nullptr;
		graphics.DeleteImage(dst);
	}

	vk::ImageCreateInfo create {};
	create.sType         = vk::StructureType::eImageCreateInfo;
	create.imageType     = vk::ImageType::e2D;
	create.extent        = {extent.width, extent.height, 1};
	create.mipLevels     = 1;
	create.arrayLayers   = 1;
	create.format        = format;
	create.tiling        = vk::ImageTiling::eOptimal;
	create.initialLayout = vk::ImageLayout::eUndefined;
	create.usage = vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst |
	               vk::ImageUsageFlagBits::eSampled;
	create.sharingMode = vk::SharingMode::eExclusive;
	create.samples     = vk::SampleCountFlagBits::e1;
	if (!graphics.CreateImage(create, dst)) {
		EXIT("failed to allocate prepared presentation image, extent=%ux%u format=%d\n",
		     extent.width, extent.height, static_cast<int>(format));
	}
}

void Presenter::Frame::Transit(vk::CommandBuffer command, vk::ImageLayout layout,
                               vk::AccessFlags2 access) {
	const auto     stage  = access == vk::AccessFlagBits2::eTransferRead ||
	                                access == vk::AccessFlagBits2::eTransferWrite
	                            ? vk::PipelineStageFlagBits2::eTransfer
	                            : vk::PipelineStageFlagBits2::eAllCommands;
	constexpr auto writes = vk::AccessFlagBits2::eTransferWrite |
	                        vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eMemoryWrite;
	if (image.state.layout == layout && image.state.access_mask == access &&
	    !static_cast<bool>(image.state.access_mask & writes)) {
		return;
	}
	vk::ImageMemoryBarrier2 barrier {};
	barrier.srcStageMask                    = image.state.pl_stage;
	barrier.srcAccessMask                   = image.state.access_mask;
	barrier.dstStageMask                    = stage;
	barrier.dstAccessMask                   = access;
	barrier.oldLayout                       = image.state.layout;
	barrier.newLayout                       = layout;
	barrier.srcQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
	barrier.image                           = image.image;
	barrier.subresourceRange.aspectMask     = vk::ImageAspectFlagBits::eColor;
	barrier.subresourceRange.baseMipLevel   = 0;
	barrier.subresourceRange.levelCount     = VK_REMAINING_MIP_LEVELS;
	barrier.subresourceRange.baseArrayLayer = 0;
	barrier.subresourceRange.layerCount     = VK_REMAINING_ARRAY_LAYERS;
	vk::DependencyInfo dependency {};
	dependency.imageMemoryBarrierCount = 1;
	dependency.pImageMemoryBarriers    = &barrier;
	command.pipelineBarrier2(dependency);
	image.state = {stage, access, layout};
	image.subresource_states.clear();
}

void Presenter::Frame::CopyFrom(CommandBuffer& command_buffer, Image& source) {
	command_buffer.EndRendering();
	auto command = command_buffer.Handle();
	source.Transit(vk::ImageLayout::eTransferSrcOptimal, vk::AccessFlagBits2::eTransferRead, {},
	               command);
	Transit(command, vk::ImageLayout::eTransferDstOptimal, vk::AccessFlagBits2::eTransferWrite);
	vk::ImageCopy copy {};
	copy.srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, source.backing.layers};
	copy.dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, image.layers};
	copy.extent         = {std::min(source.backing.extent.width, image.extent.width),
	                       std::min(source.backing.extent.height, image.extent.height), 1};
	EXIT_IF(copy.srcSubresource.layerCount != copy.dstSubresource.layerCount);
	const auto sample = ScaleChainTrace::Enabled() ? GpuTimer::BeginCommand(command) : ~0u;
	command.copyImage(source.backing.image, vk::ImageLayout::eTransferSrcOptimal, image.image,
	                  vk::ImageLayout::eTransferDstOptimal, copy);
	if (sample != ~0u) GpuTimer::EndCommand(command, sample, 'v', copy.extent.width, copy.extent.height);
}

void Presenter::Frame::Clear(CommandBuffer& command_buffer, const vk::ClearColorValue& color) {
	command_buffer.EndRendering();
	auto command = command_buffer.Handle();
	Transit(command, vk::ImageLayout::eTransferDstOptimal, vk::AccessFlagBits2::eTransferWrite);
	const vk::ImageSubresourceRange range {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
	command.clearColorImage(image.image, vk::ImageLayout::eTransferDstOptimal, &color, 1, &range);
}

class Swapchain final {
public:
	enum class Status : uint8_t { Success, Recreate, SurfaceLost };

	explicit Swapchain(WindowContext& window): m_window(window) {}
	~Swapchain();
	KYTY_CLASS_NO_COPY(Swapchain);

	void                 Create();
	void                 Recreate(bool surface_lost = false);
	[[nodiscard]] bool   NeedsResize() const;
	[[nodiscard]] Status AcquireNextImage(CommandScheduler& scheduler);
	[[nodiscard]] bool   PrepareSystemOverlay();
	void     RecordPresentCommands(CommandScheduler& scheduler, CommandBuffer& command, Presenter::Frame* source,
	                               const Presenter::Layer& overlay, bool draw_system_overlay);
	uint64_t Submit(CommandScheduler& scheduler, uint64_t producer_tick = 0);
	[[nodiscard]] Status Present();

	[[nodiscard]] uint32_t ImageCount() const noexcept {
		return static_cast<uint32_t>(m_images.size());
	}
	[[nodiscard]] vk::Format Format() const noexcept { return m_format; }
	[[nodiscard]] bool IsHdrSupported() const noexcept { return m_hdr_supported.load(); }
	bool SetHdr(bool hdr) {
		const bool changed = m_hdr_active != (hdr && IsHdrSupported());
		m_hdr_requested = hdr;
		return changed;
	}

private:
	vk::SurfaceFormatKHR SelectFormat();
	void Destroy();
	void DrawLayer(vk::CommandBuffer command, const Presenter::Layer& layer,
	               const vk::Rect2D& rect);

	void BeginScaleSample(CommandScheduler& scheduler, vk::CommandBuffer command);
	void ScaleStamp(vk::CommandBuffer command, uint32_t step);
	struct ScaleSample {
		uint64_t tick = 0;
		uint32_t frame = 0;
		uint32_t width = 0, height = 0;
		uint32_t destination_width = 0, destination_height = 0;
	};
	std::array<ScaleSample,32> m_scale_samples {};
	vk::QueryPool m_scale_pool = nullptr;
	uint32_t m_scale_bits = 0;
	uint32_t m_scale_next = 0;
	int32_t m_scale_active = -1;

	WindowContext&   m_window;
	vk::SwapchainKHR m_handle = nullptr;
	vk::Format       m_format = vk::Format::eUndefined;
	std::atomic_bool m_hdr_supported {false};
	bool             m_hdr_requested = false;
	bool             m_hdr_active    = false;
	vk::Extent2D     m_extent {};
	// Drawable pixel size observed when this swapchain was created.
	vk::Extent2D                   m_window_extent {};
	std::vector<vk::Image>         m_images;
	std::vector<vk::ImageView>     m_image_views;
	std::vector<vk::Semaphore>     m_image_acquired;
	std::vector<uint64_t>          m_image_acquired_ticks;
	std::vector<vk::Semaphore>     m_render_complete;
	std::unique_ptr<SystemOverlay> m_system_overlay;
	vk::DescriptorSetLayout        m_overlay_descriptors = nullptr;
	vk::PipelineLayout             m_overlay_layout      = nullptr;
	vk::Pipeline                   m_overlay_pipeline    = nullptr;
	vk::Sampler                    m_overlay_sampler     = nullptr;
	uint32_t                       m_image_index         = static_cast<uint32_t>(-1);
	uint32_t                       m_frame_index         = 0;
#ifdef VK_NV_LOW_LATENCY_2_EXTENSION_NAME
	bool                           m_reflex_active       = false;
	uint64_t                       m_reflex_present_id   = 0;
	vk::Semaphore                  m_reflex_semaphore    = nullptr;
	PFN_vkSetLatencySleepModeNV    m_pfn_set_sleep_mode  = nullptr;
	PFN_vkLatencySleepNV           m_pfn_latency_sleep   = nullptr;
	PFN_vkSetLatencyMarkerNV       m_pfn_set_marker      = nullptr;

	void SetReflexMarker(VkLatencyMarkerNV marker) const noexcept {
		if (!m_reflex_active || m_pfn_set_marker == nullptr || m_reflex_present_id == 0) return;
		VkSetLatencyMarkerInfoNV info {};
		info.sType     = VK_STRUCTURE_TYPE_SET_LATENCY_MARKER_INFO_NV;
		info.presentID = m_reflex_present_id;
		info.marker    = marker;
		m_pfn_set_marker(static_cast<VkDevice>(m_window.graphic_ctx.device),
		                 static_cast<VkSwapchainKHR>(m_handle), &info);
	}
#endif

public:
	[[nodiscard]] uint32_t CurrentImageIndex() const noexcept { return m_image_index; }
};

struct Presenter::Impl {
	explicit Impl(WindowContext& owner)
	    : renderer(*owner.render_context), window(owner), swapchain(owner),
	      present_scheduler(renderer, owner.graphic_ctx, true), frames(owner, present_scheduler) {
		EXIT_IF(owner.render_context == nullptr);
		swapchain.Create();
		frames.Initialize(swapchain.ImageCount(), swapchain.Format());
	}

	void RecoverSwapchain(Swapchain::Status status) {
		LOGF("Recovering Vulkan swapchain%s\n",
		     status == Swapchain::Status::SurfaceLost ? " and surface" : "");
		Common::DebugCounters::Add(Common::DebugCounters::Counter::SwapchainRecreations);
		swapchain.Recreate(status == Swapchain::Status::SurfaceLost);
		frames.SetFormat(swapchain.Format());
	}

	Image& ResolveSurface(const ImageInfo& info) {
		TextureCache::ImageDesc desc {};
		desc.info                  = info;
		desc.view_info.format      = info.pixel_format;
		desc.view_info.type        = vk::ImageViewType::e2D;
		desc.view_info.aspect      = vk::ImageAspectFlagBits::eColor;
		desc.view_info.base_level  = 0;
		desc.view_info.level_count = 1;
		desc.view_info.base_layer  = 0;
		desc.view_info.layer_count = 1;
		desc.view_info.usage       = vk::ImageUsageFlagBits::eTransferSrc;
		desc.type                  = TextureCache::BindingType::VideoOut;

		auto&      cache      = renderer.GetTextureCache();
		static std::atomic_uint traced {0};
		const bool trace = Common::EnvRead::Flips() && [&] {
			const auto n = traced.fetch_add(1);
			return n < 6u || n % 120u == 0u;
		}();
		if (trace) cache.DebugDescribeRegion("before", info.data.address, info.data.size);
		const auto image_id   = cache.FindImage(desc);
		if (trace) {
			std::fprintf(stderr, "SURFACE chosen id=%u\n", static_cast<uint32_t>(image_id.index));
			cache.DebugDescribeRegion("after", info.data.address, info.data.size);
		}
		auto&      image      = cache.GetImage(image_id);
		image.usage.video_out = true;
		cache.UpdateImage(image_id);
		return image;
	}
	void Present();

	RenderContext&        renderer;
	WindowContext&        window;
	Swapchain             swapchain;
	CommandScheduler      present_scheduler;
	Common::Mutex         present_scheduler_mutex;
	FramePool             frames;
	Common::Mutex         present_mutex;
	std::array<Layer, 2>  layers {};
	std::atomic<uint64_t> presented_overlay_revision {0};
};

vk::SurfaceFormatKHR Swapchain::SelectFormat() {
	const auto& formats    = m_window.surface_capabilities.formats;
	auto&       graphics   = m_window.graphic_ctx;
	const auto  hdr_format = std::ranges::find_if(formats, [&](const auto& candidate) {
		return candidate.colorSpace == vk::ColorSpaceKHR::eHdr10St2084EXT &&
		       IsHdrSwapchainFormat(candidate.format) &&
		       static_cast<bool>(
		           graphics.GetFormatProperties(candidate.format).optimalTilingFeatures &
		           vk::FormatFeatureFlagBits::eBlitDst);
	});
	m_hdr_supported        = Config::HdrEnabled() && hdr_format != formats.end();
	m_hdr_active           = m_hdr_requested && IsHdrSupported();
	if (m_hdr_active) {
		return *hdr_format;
	}
	if (Config::HdrEnabled() && !IsHdrSupported()) {
		LOGF("HDR10 surface unavailable; using SDR output\n");
	}
	if (formats.size() == 1 && formats.front().format == vk::Format::eUndefined) {
		return {vk::Format::eR8G8B8A8Unorm, vk::ColorSpaceKHR::eSrgbNonlinear};
	}
	for (const auto& candidate: formats) {
		if (candidate.colorSpace != vk::ColorSpaceKHR::eSrgbNonlinear) {
			continue;
		}
		switch (candidate.format) {
			case vk::Format::eB8G8R8A8Unorm:
			case vk::Format::eR8G8B8A8Unorm: return candidate;
			default: break;
		}
	}
	EXIT("no supported UNORM swapchain format\n");
}

void Swapchain::Create() {
	auto& graphics = m_window.graphic_ctx;
	EXIT_IF(graphics.device == nullptr);
	EXIT_IF(m_window.surface == nullptr);

	// Capture the size before querying surface capabilities. If the window changes
	// during creation, the next presentation will detect the newer size.
	{
		Common::LockGuard lock(m_window.mutex);
		m_window_extent = {graphics.screen_width, graphics.screen_height};
	}
	EXIT_IF(m_window_extent.width == 0);
	EXIT_IF(m_window_extent.height == 0);
	m_window.RefreshSurfaceCapabilities();
	const auto& surface = m_window.surface_capabilities;
	EXIT_NOT_IMPLEMENTED(surface.formats.empty());

	m_extent = surface.capabilities.currentExtent;
	if (m_extent.width == std::numeric_limits<uint32_t>::max()) {
		m_extent.width =
		    std::clamp(m_window_extent.width, surface.capabilities.minImageExtent.width,
		               surface.capabilities.maxImageExtent.width);
		m_extent.height =
		    std::clamp(m_window_extent.height, surface.capabilities.minImageExtent.height,
		               surface.capabilities.maxImageExtent.height);
	}
	uint32_t image_count = surface.capabilities.minImageCount + 1;
	if (surface.capabilities.maxImageCount != 0) {
		image_count = std::min(image_count, surface.capabilities.maxImageCount);
	}
	const auto transform =
	    surface.capabilities.supportedTransforms & vk::SurfaceTransformFlagBitsKHR::eIdentity
	        ? vk::SurfaceTransformFlagBitsKHR::eIdentity
	        : surface.capabilities.currentTransform;
	const auto composite =
	    surface.capabilities.supportedCompositeAlpha & vk::CompositeAlphaFlagBitsKHR::eOpaque
	        ? vk::CompositeAlphaFlagBitsKHR::eOpaque
	        : vk::CompositeAlphaFlagBitsKHR::eInherit;

	const auto format = SelectFormat();
	m_format                      = format.format;
	const auto swapchain_features = graphics.GetFormatProperties(m_format).optimalTilingFeatures;
	if (!static_cast<bool>(swapchain_features & vk::FormatFeatureFlagBits::eBlitDst)) {
		EXIT("swapchain format cannot be a blit destination: format=%d\n",
		     static_cast<int>(m_format));
	}

	vk::SwapchainCreateInfoKHR create_info {};
	create_info.sType            = vk::StructureType::eSwapchainCreateInfoKHR;
	create_info.surface          = m_window.surface;
	create_info.minImageCount    = image_count;
	create_info.imageFormat      = format.format;
	create_info.imageColorSpace  = format.colorSpace;
	create_info.imageExtent      = m_extent;
	create_info.imageArrayLayers = 1;
	create_info.imageUsage =
	    vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferDst;
	create_info.imageSharingMode = vk::SharingMode::eExclusive;
	create_info.preTransform     = transform;
	create_info.compositeAlpha   = composite;
	switch (Config::GetPresentMode()) {
		case Config::PresentMode::Mailbox:
			create_info.presentMode = vk::PresentModeKHR::eMailbox;
			break;
		case Config::PresentMode::Immediate:
			create_info.presentMode = vk::PresentModeKHR::eImmediate;
			break;
		case Config::PresentMode::Fifo:
		default: create_info.presentMode = vk::PresentModeKHR::eFifo; break;
	}
	if (std::find(surface.present_modes.begin(), surface.present_modes.end(),
	              create_info.presentMode) == surface.present_modes.end()) {
		LOGF("warning: requested present mode is unavailable; falling back to Fifo\n");
		create_info.presentMode = vk::PresentModeKHR::eFifo;
	}
	create_info.clipped = VK_TRUE;
#if defined(_WIN32)
	// Prevent NVIDIA/Win11 24H2 fullscreen exclusive / Legacy Flip promotion that freezes scanout
	// on physical displays when the window matches monitor extent (unless KYTY_FULLSCREEN_EXCLUSIVE=1).
	struct KytySurfaceFullScreenExclusiveInfoEXT {
		VkStructureType sType;
		void*           pNext;
		int32_t         fullScreenExclusive;
	};
	KytySurfaceFullScreenExclusiveInfoEXT fse_info {};
	const bool allow_fse = [] {
		const char* v = std::getenv("KYTY_FULLSCREEN_EXCLUSIVE");
		return v != nullptr && v[0] == '1';
	}();
	if (m_window.full_screen_exclusive_ext && !allow_fse) {
		fse_info.sType               = VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_INFO_EXT;
		fse_info.pNext               = const_cast<void*>(create_info.pNext);
		fse_info.fullScreenExclusive = 2; // VK_FULL_SCREEN_EXCLUSIVE_DISALLOWED_EXT
		create_info.pNext            = &fse_info;
		std::fprintf(stderr, "SWAPCHAIN_FSE mode=disallowed\n");
	}
#endif
#ifdef VK_NV_LOW_LATENCY_2_EXTENSION_NAME
	uint32_t reflex_mode = 0u; // 0=off, 1=on, 2=boost
	if (!StreamlineDlss::IsInitialized()) {
		reflex_mode = StreamlineDlss::RequestedNativeReflexMode();
	}
	VkSwapchainLatencyCreateInfoNV latency_ci {};
	if (reflex_mode > 0u) {
		m_pfn_set_sleep_mode = reinterpret_cast<PFN_vkSetLatencySleepModeNV>(
		    graphics.device.getProcAddr("vkSetLatencySleepModeNV"));
		m_pfn_latency_sleep = reinterpret_cast<PFN_vkLatencySleepNV>(
		    graphics.device.getProcAddr("vkLatencySleepNV"));
		m_pfn_set_marker = reinterpret_cast<PFN_vkSetLatencyMarkerNV>(
		    graphics.device.getProcAddr("vkSetLatencyMarkerNV"));
		if (m_pfn_set_sleep_mode != nullptr && m_pfn_latency_sleep != nullptr && m_pfn_set_marker != nullptr) {
			latency_ci.sType             = VK_STRUCTURE_TYPE_SWAPCHAIN_LATENCY_CREATE_INFO_NV;
			latency_ci.pNext             = const_cast<void*>(create_info.pNext);
			latency_ci.latencyModeEnable = VK_TRUE;
			create_info.pNext            = &latency_ci;
		} else {
			reflex_mode = 0u;
		}
	}
#endif
	RequireVulkanSuccess(graphics.device.createSwapchainKHR(&create_info, nullptr, &m_handle),
	                     "vkCreateSwapchainKHR");
	EXIT_IF(m_handle == nullptr);
	LOGF("Vulkan presentation: %s\n", m_hdr_active ? "HDR10 (PQ)" : "SDR");
#ifdef VK_NV_LOW_LATENCY_2_EXTENSION_NAME
	if (reflex_mode > 0u) {
		vk::SemaphoreTypeCreateInfo tl {};
		tl.semaphoreType = vk::SemaphoreType::eTimeline;
		tl.initialValue  = 0;
		vk::SemaphoreCreateInfo sci {};
		sci.pNext = &tl;
		if (graphics.device.createSemaphore(&sci, nullptr, &m_reflex_semaphore) == vk::Result::eSuccess) {
			VkLatencySleepModeInfoNV mode_info {};
			mode_info.sType           = VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV;
			mode_info.lowLatencyMode  = VK_TRUE;
			mode_info.lowLatencyBoost = (reflex_mode == StreamlineDlss::Core::kReflexLowLatencyBoost)
			                                ? VK_TRUE
			                                : VK_FALSE;
			if (m_pfn_set_sleep_mode(static_cast<VkDevice>(graphics.device),
			                         static_cast<VkSwapchainKHR>(m_handle), &mode_info) == VK_SUCCESS) {
				m_reflex_active     = true;
				m_reflex_present_id = 0;
				StreamlineDlss::SetNativeReflexActive(true);
				LOGF("NVIDIA Reflex (VK_NV_low_latency2): active (mode=%s)\n",
				     StreamlineDlss::Core::ReflexModeToString(reflex_mode));
			} else {
				graphics.device.destroySemaphore(m_reflex_semaphore, nullptr);
				m_reflex_semaphore = nullptr;
			}
		}
	}
#endif

	m_images = EnumerateVulkan<vk::Image>(
	    "vkGetSwapchainImagesKHR", [&](uint32_t* count, vk::Image* images) {
		    return graphics.device.getSwapchainImagesKHR(m_handle, count, images);
	    });
	EXIT_NOT_IMPLEMENTED(m_images.empty());

	m_image_views.resize(m_images.size());
	for (size_t i = 0; i < m_images.size(); i++) {
		vk::ImageViewCreateInfo view {};
		view.sType                           = vk::StructureType::eImageViewCreateInfo;
		view.image                           = m_images[i];
		view.viewType                        = vk::ImageViewType::e2D;
		view.format                          = m_format;
		view.components                      = {};
		view.subresourceRange.aspectMask     = vk::ImageAspectFlagBits::eColor;
		view.subresourceRange.baseArrayLayer = 0;
		view.subresourceRange.baseMipLevel   = 0;
		view.subresourceRange.layerCount     = 1;
		view.subresourceRange.levelCount     = 1;
		RequireVulkanSuccess(graphics.device.createImageView(&view, nullptr, &m_image_views[i]),
		                     "vkCreateImageView");
		EXIT_IF(m_image_views[i] == nullptr);
	}

	vk::SemaphoreCreateInfo semaphore_info {};
	semaphore_info.sType = vk::StructureType::eSemaphoreCreateInfo;
	m_image_acquired.resize(m_images.size());
	m_image_acquired_ticks.assign(m_images.size(), 0);
	m_render_complete.resize(m_images.size());
	for (size_t i = 0; i < m_images.size(); i++) {
		RequireVulkanSuccess(
		    graphics.device.createSemaphore(&semaphore_info, nullptr, &m_image_acquired[i]),
		    "create swapchain image-acquired semaphore");
		RequireVulkanSuccess(
		    graphics.device.createSemaphore(&semaphore_info, nullptr, &m_render_complete[i]),
		    "create swapchain render-complete semaphore");
	}
	m_image_index = static_cast<uint32_t>(-1);
	m_frame_index = 0;
}

Swapchain::~Swapchain() {
	Destroy();
	if (m_scale_pool) m_window.graphic_ctx.device.destroyQueryPool(m_scale_pool);
}

void Swapchain::Destroy() {
	if (m_handle == nullptr && m_image_acquired.empty() && m_render_complete.empty() &&
	    m_image_views.empty()) {
		return;
	}
	auto& graphics = m_window.graphic_ctx;

	if (graphics.present_queue != nullptr) {
		QueueLockGuard pq_lock(graphics.present_queue_mutex, "swapchain.cpp:destroy_pq");
		RequireVulkanSuccess(graphics.present_queue.waitIdle(), "wait for swapchain present queue");
	}
	{
		CommandRecorder::SyncQueue(); // before the queue lock
		QueueLockGuard queue_lock(graphics.queue_mutex, "swapchain.cpp:652");
		RequireVulkanSuccess(graphics.queue.waitIdle(), "wait for swapchain queue");
	}
	if (m_system_overlay != nullptr) {
		m_system_overlay->ReleaseVulkan();
	}
	graphics.device.destroyPipeline(m_overlay_pipeline, nullptr);
	graphics.device.destroyPipelineLayout(m_overlay_layout, nullptr);
	graphics.device.destroyDescriptorSetLayout(m_overlay_descriptors, nullptr);
	graphics.device.destroySampler(m_overlay_sampler, nullptr);
	m_overlay_pipeline    = nullptr;
	m_overlay_layout      = nullptr;
	m_overlay_descriptors = nullptr;
	m_overlay_sampler     = nullptr;

	for (const auto semaphore: m_image_acquired) {
		if (semaphore != nullptr) {
			graphics.device.destroySemaphore(semaphore, nullptr);
		}
	}
	for (const auto semaphore: m_render_complete) {
		if (semaphore != nullptr) {
			graphics.device.destroySemaphore(semaphore, nullptr);
		}
	}
	for (const auto view: m_image_views) {
		if (view != nullptr) {
			graphics.device.destroyImageView(view, nullptr);
		}
	}
#ifdef VK_NV_LOW_LATENCY_2_EXTENSION_NAME
	if (m_reflex_semaphore != nullptr) {
		graphics.device.destroySemaphore(m_reflex_semaphore, nullptr);
		m_reflex_semaphore = nullptr;
	}
	if (m_reflex_active) {
		m_reflex_active = false;
		StreamlineDlss::SetNativeReflexActive(false);
	}
	m_reflex_present_id  = 0;
	m_pfn_set_sleep_mode = nullptr;
	m_pfn_latency_sleep  = nullptr;
	m_pfn_set_marker     = nullptr;
#endif
	if (m_handle != nullptr) {
		graphics.device.destroySwapchainKHR(m_handle, nullptr);
	}

	m_handle        = nullptr;
	m_format        = vk::Format::eUndefined;
	m_extent        = {};
	m_window_extent = {};
	m_image_index   = static_cast<uint32_t>(-1);
	m_frame_index   = 0;
	m_images.clear();
	m_image_views.clear();
	m_image_acquired.clear();
	m_image_acquired_ticks.clear();
	m_render_complete.clear();
}

void Swapchain::Recreate(bool surface_lost) {
	Destroy();
	if (surface_lost) {
#if defined(__APPLE__)
		// Surface recreation goes through SDL_Vulkan_CreateSurface, which touches the
		// window's view/layer and must run on the main thread on macOS.
		EXIT_IF(!SDL_RunOnMainThread(
		    [](void* window) { static_cast<WindowContext*>(window)->RecreateSurface(); }, &m_window,
		    true));
#else
		m_window.RecreateSurface();
#endif
	}
	Create();
}

bool Swapchain::NeedsResize() const {
	Common::LockGuard lock(m_window.mutex);
	return m_window_extent.width != m_window.graphic_ctx.screen_width ||
	       m_window_extent.height != m_window.graphic_ctx.screen_height;
}

Swapchain::Status Swapchain::AcquireNextImage(CommandScheduler& scheduler) {
	EXIT_IF(m_handle == nullptr || m_frame_index >= m_image_acquired.size());
	// Repeated frames can wrap the semaphore ring without acquiring a new source frame.
	// Wait for the submission that consumed this slot before signaling it again.
	{
		WaitBreakdown::Scope wb_scope(WaitBreakdown::Site::Swapchain);
		scheduler.Wait(m_image_acquired_ticks[m_frame_index]);
	}
#ifdef VK_NV_LOW_LATENCY_2_EXTENSION_NAME
	if (m_reflex_active && m_pfn_latency_sleep != nullptr && m_reflex_semaphore != nullptr) {
		const uint64_t next_id = ++m_reflex_present_id;
		VkLatencySleepInfoNV sleep_info {};
		sleep_info.sType           = VK_STRUCTURE_TYPE_LATENCY_SLEEP_INFO_NV;
		sleep_info.signalSemaphore = static_cast<VkSemaphore>(m_reflex_semaphore);
		sleep_info.value           = next_id;
		if (m_pfn_latency_sleep(static_cast<VkDevice>(m_window.graphic_ctx.device),
		                        static_cast<VkSwapchainKHR>(m_handle), &sleep_info) == VK_SUCCESS) {
			vk::SemaphoreWaitInfo wi {};
			wi.semaphoreCount = 1;
			wi.pSemaphores    = &m_reflex_semaphore;
			wi.pValues        = &next_id;
			(void)m_window.graphic_ctx.device.waitSemaphores(&wi, 2000000000ULL);
		}
		SetReflexMarker(VK_LATENCY_MARKER_SIMULATION_START_NV);
	}
#endif
	if (StreamlineDlss::FgActive()) {
		StreamlineDlss::OnBeforeAcquire();
	}
	m_image_index     = static_cast<uint32_t>(-1);
	const auto result = m_window.graphic_ctx.device.acquireNextImageKHR(
	    m_handle, std::numeric_limits<uint64_t>::max(), m_image_acquired[m_frame_index], nullptr,
	    &m_image_index);
	switch (result) {
		case vk::Result::eSuccess: break;
		case vk::Result::eSuboptimalKHR:
			LOGF("vkAcquireNextImageKHR returned vk::Result::eSuboptimalKHR\n");
			return Status::Recreate;
		case vk::Result::eErrorOutOfDateKHR:
			LOGF("vkAcquireNextImageKHR returned vk::Result::eErrorOutOfDateKHR\n");
			return Status::Recreate;
		case vk::Result::eErrorUnknown:
			LOGF("vkAcquireNextImageKHR returned vk::Result::eErrorUnknown\n");
			return Status::Recreate;
		case vk::Result::eErrorSurfaceLostKHR:
			LOGF("vkAcquireNextImageKHR returned vk::Result::eErrorSurfaceLostKHR\n");
			return Status::SurfaceLost;
		default: EXIT("vkAcquireNextImageKHR failed: %s\n", vk::to_string(result).c_str());
	}
	EXIT_IF(m_image_index >= m_images.size());
	return Status::Success;
}

bool Swapchain::PrepareSystemOverlay() {
	if (m_system_overlay == nullptr) {
		m_system_overlay = std::make_unique<SystemOverlay>(m_window.graphic_ctx);
	}
	return m_system_overlay->PrepareFrame(m_extent, m_format, ImageCount());
}

static vk::Rect2D FitAspect(const vk::Extent3D& source, const vk::Extent2D& target) {
	const uint64_t src_w = std::max(source.width, 1u);
	const uint64_t src_h = std::max(source.height, 1u);
	uint32_t       w     = target.width;
	uint32_t       h     = target.height;
	if (src_w * h > src_h * w) {
		h = std::max<uint32_t>(1, static_cast<uint32_t>(src_h * w / src_w));
	} else {
		w = std::max<uint32_t>(1, static_cast<uint32_t>(src_w * h / src_h));
	}
	return {{static_cast<int32_t>((target.width - w) / 2),
	         static_cast<int32_t>((target.height - h) / 2)},
	        {w, h}};
}

void Swapchain::DrawLayer(vk::CommandBuffer command, const Presenter::Layer& layer,
                          const vk::Rect2D& rect) {
	auto device = m_window.graphic_ctx.device;
	if (m_overlay_pipeline == nullptr) {
		vk::SamplerCreateInfo sampler {};
		sampler.magFilter    = vk::Filter::eLinear;
		sampler.minFilter    = vk::Filter::eLinear;
		sampler.addressModeU = vk::SamplerAddressMode::eClampToEdge;
		sampler.addressModeV = vk::SamplerAddressMode::eClampToEdge;
		sampler.addressModeW = vk::SamplerAddressMode::eClampToEdge;
		RequireVulkanSuccess(device.createSampler(&sampler, nullptr, &m_overlay_sampler),
		                     "create video-out overlay sampler");
		const vk::DescriptorSetLayoutBinding binding {0, vk::DescriptorType::eCombinedImageSampler,
		                                              1, vk::ShaderStageFlagBits::eFragment};
		vk::DescriptorSetLayoutCreateInfo    descriptors {};
		descriptors.flags        = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR;
		descriptors.bindingCount = 1;
		descriptors.pBindings    = &binding;
		RequireVulkanSuccess(
		    device.createDescriptorSetLayout(&descriptors, nullptr, &m_overlay_descriptors),
		    "create video-out overlay descriptor layout");
		const vk::PushConstantRange alpha {vk::ShaderStageFlagBits::eFragment, 0, sizeof(uint32_t)};
		vk::PipelineLayoutCreateInfo layout {};
		layout.setLayoutCount         = 1;
		layout.pSetLayouts            = &m_overlay_descriptors;
		layout.pushConstantRangeCount = 1;
		layout.pPushConstantRanges    = &alpha;
		RequireVulkanSuccess(device.createPipelineLayout(&layout, nullptr, &m_overlay_layout),
		                     "create video-out overlay pipeline layout");
		const auto vertex   = CompileSPV(GPU_BLIT_FS_TRIANGLE_SPV, device);
		const auto fragment = CompileSPV(GPU_VIDEO_OUT_OVERLAY_SPV, device);
		std::array<vk::PipelineShaderStageCreateInfo, 2> stages {};
		stages[0].stage  = vk::ShaderStageFlagBits::eVertex;
		stages[0].module = vertex;
		stages[0].pName  = "main";
		stages[1].stage  = vk::ShaderStageFlagBits::eFragment;
		stages[1].module = fragment;
		stages[1].pName  = "main";
		vk::PipelineVertexInputStateCreateInfo   vertex_input {};
		vk::PipelineInputAssemblyStateCreateInfo assembly {};
		assembly.topology = vk::PrimitiveTopology::eTriangleList;
		vk::PipelineViewportStateCreateInfo viewport {};
		viewport.viewportCount = 1;
		viewport.scissorCount  = 1;
		vk::PipelineRasterizationStateCreateInfo rasterization {};
		rasterization.lineWidth = 1.0f;
		vk::PipelineMultisampleStateCreateInfo multisample {};
		multisample.rasterizationSamples = vk::SampleCountFlagBits::e1;
		vk::PipelineColorBlendAttachmentState attachment {};
		attachment.blendEnable         = VK_TRUE;
		attachment.srcColorBlendFactor = vk::BlendFactor::eOne;
		attachment.dstColorBlendFactor = vk::BlendFactor::eOneMinusSrcAlpha;
		attachment.srcAlphaBlendFactor = vk::BlendFactor::eOne;
		attachment.dstAlphaBlendFactor = vk::BlendFactor::eOneMinusSrcAlpha;
		attachment.colorWriteMask = vk::ColorComponentFlagBits::eR |
		                            vk::ColorComponentFlagBits::eG |
		                            vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA;
		vk::PipelineColorBlendStateCreateInfo blend {};
		blend.attachmentCount = 1;
		blend.pAttachments    = &attachment;
		const std::array dynamic_states {vk::DynamicState::eViewport, vk::DynamicState::eScissor};
		vk::PipelineDynamicStateCreateInfo dynamic {};
		dynamic.dynamicStateCount = static_cast<uint32_t>(dynamic_states.size());
		dynamic.pDynamicStates    = dynamic_states.data();
		vk::PipelineRenderingCreateInfo rendering {};
		rendering.colorAttachmentCount    = 1;
		rendering.pColorAttachmentFormats = &m_format;
		vk::GraphicsPipelineCreateInfo create {};
		create.pNext               = &rendering;
		create.stageCount          = static_cast<uint32_t>(stages.size());
		create.pStages             = stages.data();
		create.pVertexInputState   = &vertex_input;
		create.pInputAssemblyState = &assembly;
		create.pViewportState      = &viewport;
		create.pRasterizationState = &rasterization;
		create.pMultisampleState   = &multisample;
		create.pColorBlendState    = &blend;
		create.pDynamicState       = &dynamic;
		create.layout              = m_overlay_layout;
		RequireVulkanSuccess(
		    device.createGraphicsPipelines(nullptr, 1, &create, nullptr, &m_overlay_pipeline),
		    "create video-out overlay pipeline");
		device.destroyShaderModule(fragment, nullptr);
		device.destroyShaderModule(vertex, nullptr);
	}
	auto& frame = *layer.frame;
	if (frame.view == nullptr) {
		vk::ImageViewCreateInfo view {};
		view.image            = frame.image.image;
		view.viewType         = vk::ImageViewType::e2D;
		view.format           = frame.image.format;
		view.subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
		RequireVulkanSuccess(device.createImageView(&view, nullptr, &frame.view),
		                     "create video-out overlay image view");
	}
	const vk::DescriptorImageInfo image {m_overlay_sampler, frame.view,
	                                     vk::ImageLayout::eShaderReadOnlyOptimal};
	vk::WriteDescriptorSet        write {};
	write.dstBinding      = 0;
	write.descriptorCount = 1;
	write.descriptorType  = vk::DescriptorType::eCombinedImageSampler;
	write.pImageInfo      = &image;
	command.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, m_overlay_layout, 0, 1, &write);
	// The main bus ignores alpha.
	const uint32_t flags = (layer.premultiplied_alpha ? 1u : 0u) | (m_hdr_active ? 2u : 0u) |
	                       (frame.hdr ? 4u : 0u) |
	                       (frame.image.format == vk::Format::eR16G16B16A16Sfloat ? 8u : 0u) |
	                       (layer.bus == 0 ? 16u : 0u);
	command.pushConstants(m_overlay_layout, vk::ShaderStageFlagBits::eFragment, 0,
	                      sizeof(flags), &flags);
	command.bindPipeline(vk::PipelineBindPoint::eGraphics, m_overlay_pipeline);
	vk::RenderingAttachmentInfo attachment {};
	attachment.imageView   = m_image_views[m_image_index];
	attachment.imageLayout = vk::ImageLayout::eColorAttachmentOptimal;
	attachment.loadOp      = vk::AttachmentLoadOp::eLoad;
	attachment.storeOp     = vk::AttachmentStoreOp::eStore;
	vk::RenderingInfo rendering {};
	rendering.renderArea.extent    = m_extent;
	rendering.layerCount           = 1;
	rendering.colorAttachmentCount = 1;
	rendering.pColorAttachments    = &attachment;
	command.beginRendering(&rendering);
	const vk::Viewport viewport {static_cast<float>(rect.offset.x),
	                             static_cast<float>(rect.offset.y),
	                             static_cast<float>(rect.extent.width),
	                             static_cast<float>(rect.extent.height),
	                             0.0f,
	                             1.0f};
	command.setViewport(0, 1, &viewport);
	command.setScissor(0, 1, &rect);
	command.draw(3, 1, 0, 0);
	command.endRendering();
}

void Swapchain::BeginScaleSample(CommandScheduler& scheduler, vk::CommandBuffer command) {
	auto& graphics = m_window.graphic_ctx;
	auto& sample = m_scale_samples[m_scale_next];
	if (!m_scale_pool) {
		const auto families = graphics.physical_device.getQueueFamilyProperties();
		m_scale_bits = families[graphics.queue_family].timestampValidBits;
		if (m_scale_bits == 0) return;
		vk::QueryPoolCreateInfo info {};
		info.queryType = vk::QueryType::eTimestamp;
		info.queryCount = static_cast<uint32_t>(4u * m_scale_samples.size());
		const auto created = graphics.device.createQueryPool(info);
		if (created.result != vk::Result::eSuccess) return;
		m_scale_pool = created.value;
	}
	if (sample.tick != 0) {
		if (!scheduler.IsFree(sample.tick)) return;
		std::array<uint64_t,4> timestamps {};
		const auto result = graphics.device.getQueryPoolResults(
		    m_scale_pool, 4u*m_scale_next, 4u, sizeof(timestamps), timestamps.data(),
		    sizeof(uint64_t), vk::QueryResultFlagBits::e64);
		if (result == vk::Result::eNotReady) return;
		if (result == vk::Result::eSuccess) {
			const auto mask = m_scale_bits >= 64u ? ~0ull : ((1ull << m_scale_bits) - 1u);
			const double scale = graphics.physical_device_properties.limits.timestampPeriod / 1000.0;
			const double blit_us = ((timestamps[2]-timestamps[1]) & mask) * scale;
			const double batch_us = ((timestamps[3]-timestamps[0]) & mask) * scale;
			std::fprintf(stderr,
			             "SCALE_PRESENT_GPU frame=%u src=%ux%u dst=%ux%u blit_us=%.3f record_us=%.3f\n",
			             sample.frame, sample.width, sample.height,
			             sample.destination_width, sample.destination_height, blit_us, batch_us);
		}
	}
	sample = {};
	m_scale_active = static_cast<int32_t>(m_scale_next);
	m_scale_next = (m_scale_next + 1u) % m_scale_samples.size();
	command.resetQueryPool(m_scale_pool, 4u*static_cast<uint32_t>(m_scale_active), 4u);
	ScaleStamp(command, 0);
}

void Swapchain::ScaleStamp(vk::CommandBuffer command, uint32_t step) {
	if (m_scale_active >= 0)
		command.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, m_scale_pool,
		                        4u*static_cast<uint32_t>(m_scale_active)+step);
}

void Swapchain::RecordPresentCommands(CommandScheduler& scheduler, CommandBuffer& command, Presenter::Frame* source,
                                      const Presenter::Layer& overlay, bool draw_system_overlay) {
	EXIT_IF(m_image_index >= m_images.size());
	auto       vk_command      = command.Handle();
	const bool convert_source  = source != nullptr && source->hdr && !m_hdr_active;
	const bool blit_source     = source != nullptr && !convert_source;
	if (blit_source && ScaleChainTrace::Enabled() && ScaleChainTrace::world_frame.load(std::memory_order_relaxed) != 0)
		BeginScaleSample(scheduler, vk_command);
	// The overlays bind their own graphics pipelines and set their own dynamic state
	// (KYTY_FIX_DRAW_STATE_FILTER).
	command.InvalidateGraphicsState();
	const bool draw_overlay    = overlay.frame != nullptr;
	const bool draw_attachment = convert_source || draw_overlay || draw_system_overlay;
	if (blit_source) {
		source->Transit(vk_command, vk::ImageLayout::eTransferSrcOptimal,
		                vk::AccessFlagBits2::eTransferRead);
	}
	if (convert_source) {
		source->Transit(vk_command, vk::ImageLayout::eShaderReadOnlyOptimal,
		                vk::AccessFlagBits2::eShaderRead);
	}
	if (draw_overlay) {
		overlay.frame->Transit(vk_command, vk::ImageLayout::eShaderReadOnlyOptimal,
		                       vk::AccessFlagBits2::eShaderRead);
	}

	vk::ImageMemoryBarrier to_transfer {};
	to_transfer.sType                           = vk::StructureType::eImageMemoryBarrier;
	to_transfer.dstAccessMask                   = vk::AccessFlagBits::eTransferWrite;
	to_transfer.oldLayout                       = vk::ImageLayout::eUndefined;
	to_transfer.newLayout                       = vk::ImageLayout::eTransferDstOptimal;
	to_transfer.srcQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
	to_transfer.dstQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
	to_transfer.image                           = m_images[m_image_index];
	to_transfer.subresourceRange.aspectMask     = vk::ImageAspectFlagBits::eColor;
	to_transfer.subresourceRange.baseMipLevel   = 0;
	to_transfer.subresourceRange.levelCount     = 1;
	to_transfer.subresourceRange.baseArrayLayer = 0;
	to_transfer.subresourceRange.layerCount     = 1;
	// Match the acquire wait stage so the layout transition cannot precede acquisition.
	vk_command.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
	                           vk::PipelineStageFlagBits::eTransfer, vk::DependencyFlags {}, 0,
	                           nullptr, 0, nullptr, 1, &to_transfer);

	const auto* aspect_source = source != nullptr ? source : overlay.frame;
	const auto  game_rect     = !Config::StretchEnabled() && aspect_source != nullptr
	                               ? FitAspect(aspect_source->image.extent, m_extent)
	                               : vk::Rect2D {{0, 0}, m_extent};
	if (source == nullptr || game_rect.extent != m_extent) {
		const vk::ClearColorValue black {};
		vk_command.clearColorImage(m_images[m_image_index], vk::ImageLayout::eTransferDstOptimal,
		                           &black, 1, &to_transfer.subresourceRange);
		if (blit_source) {
			vk::ImageMemoryBarrier after_clear = to_transfer;
			after_clear.srcAccessMask          = vk::AccessFlagBits::eTransferWrite;
			after_clear.oldLayout              = vk::ImageLayout::eTransferDstOptimal;
			vk_command.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
			                           vk::PipelineStageFlagBits::eTransfer,
			                           vk::DependencyFlags {}, 0, nullptr, 0, nullptr, 1,
			                           &after_clear);
		}
	}
	if (blit_source) {
		vk::ImageBlit region {};
		region.srcSubresource.aspectMask     = vk::ImageAspectFlagBits::eColor;
		region.srcSubresource.mipLevel       = 0;
		region.srcSubresource.baseArrayLayer = 0;
		region.srcSubresource.layerCount     = 1;
		region.srcOffsets[1].x               = static_cast<int>(source->image.extent.width);
		region.srcOffsets[1].y               = static_cast<int>(source->image.extent.height);
		region.srcOffsets[1].z               = 1;
		region.dstSubresource.aspectMask     = vk::ImageAspectFlagBits::eColor;
		region.dstSubresource.mipLevel       = 0;
		region.dstSubresource.baseArrayLayer = 0;
		region.dstSubresource.layerCount     = 1;
		region.dstOffsets[0].x = game_rect.offset.x;
		region.dstOffsets[0].y = game_rect.offset.y;
		region.dstOffsets[1].x = game_rect.offset.x + static_cast<int>(game_rect.extent.width);
		region.dstOffsets[1].y = game_rect.offset.y + static_cast<int>(game_rect.extent.height);
		region.dstOffsets[1].z               = 1;
		if (m_scale_active >= 0) {
			auto& sample = m_scale_samples[static_cast<uint32_t>(m_scale_active)];
			sample.frame = DebugPresentCount().load(std::memory_order_relaxed);
			sample.width = source->image.extent.width;
			sample.height = source->image.extent.height;
			sample.destination_width = game_rect.extent.width;
			sample.destination_height = game_rect.extent.height;
			ScaleStamp(vk_command, 1);
		}
		if (ScaleChainTrace::Detail()) {
			std::fprintf(stderr, "SCALE_BLIT src=%ux%u dst=%dx%d..%dx%d swapchain=%ux%u filter=linear\n",
			             source->image.extent.width, source->image.extent.height,
			             region.dstOffsets[0].x, region.dstOffsets[0].y,
			             region.dstOffsets[1].x, region.dstOffsets[1].y, m_extent.width, m_extent.height);
		}
		vk_command.blitImage(source->image.image, vk::ImageLayout::eTransferSrcOptimal,
		                     m_images[m_image_index], vk::ImageLayout::eTransferDstOptimal, 1,
		                     &region, vk::Filter::eLinear);
		ScaleStamp(vk_command, 2);
	}

	vk::ImageMemoryBarrier to_present {};
	to_present.sType               = vk::StructureType::eImageMemoryBarrier;
	to_present.srcAccessMask       = vk::AccessFlagBits::eTransferWrite;
	to_present.dstAccessMask       = draw_attachment ? vk::AccessFlagBits::eColorAttachmentRead |
	                                                       vk::AccessFlagBits::eColorAttachmentWrite
	                                                 : vk::AccessFlagBits::eMemoryRead;
	to_present.oldLayout           = vk::ImageLayout::eTransferDstOptimal;
	to_present.newLayout           = draw_attachment ? vk::ImageLayout::eColorAttachmentOptimal
	                                                 : vk::ImageLayout::ePresentSrcKHR;
	to_present.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	to_present.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	to_present.image               = m_images[m_image_index];
	to_present.subresourceRange.aspectMask     = vk::ImageAspectFlagBits::eColor;
	to_present.subresourceRange.baseMipLevel   = 0;
	to_present.subresourceRange.levelCount     = 1;
	to_present.subresourceRange.baseArrayLayer = 0;
	to_present.subresourceRange.layerCount     = 1;
	vk_command.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
	                           draw_attachment ? vk::PipelineStageFlagBits::eColorAttachmentOutput
	                                           : vk::PipelineStageFlagBits::eAllCommands,
	                           vk::DependencyFlagBits::eByRegion, 0, nullptr, 0, nullptr, 1,
	                           &to_present);
	if (draw_attachment) {
		// Each pass blends over the color writes of the previous one.
		to_present.srcAccessMask      = vk::AccessFlagBits::eColorAttachmentWrite;
		to_present.oldLayout          = vk::ImageLayout::eColorAttachmentOptimal;
		const auto attachment_barrier = [&] {
			vk_command.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput,
			                           vk::PipelineStageFlagBits::eColorAttachmentOutput,
			                           vk::DependencyFlagBits::eByRegion, 0, nullptr, 0, nullptr, 1,
			                           &to_present);
		};
		if (convert_source) {
			DrawLayer(vk_command, {source, 0, false}, game_rect);
			if (draw_overlay || draw_system_overlay) {
				attachment_barrier();
			}
		}
		if (draw_overlay) {
			DrawLayer(vk_command, overlay, game_rect);
			if (draw_system_overlay) {
				attachment_barrier();
			}
		}
		if (draw_system_overlay) {
			m_system_overlay->Record(vk_command, m_image_views[m_image_index]);
		}
		to_present.dstAccessMask = vk::AccessFlagBits::eMemoryRead;
		to_present.newLayout     = vk::ImageLayout::ePresentSrcKHR;
		vk_command.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput,
		                           vk::PipelineStageFlagBits::eAllCommands,
		                           vk::DependencyFlagBits::eByRegion, 0, nullptr, 0, nullptr, 1,
		                           &to_present);
	}
	if (StreamlineDlss::FgActive()) {
		StreamlineDlss::SceneAttachment backbuffer {};
		backbuffer.image  = m_images[m_image_index];
		backbuffer.view   = m_image_views[m_image_index];
		backbuffer.format = m_format;
		backbuffer.layout = vk::ImageLayout::ePresentSrcKHR;
		backbuffer.usage  = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eColorAttachment;
		backbuffer.width  = m_extent.width;
		backbuffer.height = m_extent.height;
		StreamlineDlss::TagFrameForPresent(vk_command, backbuffer, m_extent);
	}
	ScaleStamp(vk_command, 3);
}

uint64_t Swapchain::Submit(CommandScheduler& scheduler, uint64_t producer_tick) {
	EXIT_IF(m_frame_index >= m_image_acquired.size() || m_image_index >= m_render_complete.size());
	SubmitInfo submit;
	submit.AddWait(m_image_acquired[m_frame_index], 1, vk::PipelineStageFlagBits::eTransfer);
	if (m_window.graphic_ctx.present_queue != nullptr && producer_tick != 0 &&
	    m_window.render_context != nullptr) {
		submit.AddWait(m_window.render_context->GetCommandScheduler().GetMasterSemaphore().Handle(),
		               producer_tick, vk::PipelineStageFlagBits::eTransfer);
	}
	submit.AddSignal(m_render_complete[m_image_index]);
#ifdef VK_NV_LOW_LATENCY_2_EXTENSION_NAME
	SetReflexMarker(VK_LATENCY_MARKER_SIMULATION_END_NV);
	SetReflexMarker(VK_LATENCY_MARKER_RENDERSUBMIT_START_NV);
#endif
	if (StreamlineDlss::FgActive()) {
		StreamlineDlss::OnBeforeSubmit();
	}
	const auto tick                       = scheduler.Submit(submit);
	if (StreamlineDlss::FgActive()) {
		StreamlineDlss::OnAfterSubmit();
	}
#ifdef VK_NV_LOW_LATENCY_2_EXTENSION_NAME
	SetReflexMarker(VK_LATENCY_MARKER_RENDERSUBMIT_END_NV);
#endif
	m_image_acquired_ticks[m_frame_index] = tick;
	if (m_scale_active >= 0) {
		m_scale_samples[static_cast<uint32_t>(m_scale_active)].tick = tick;
		m_scale_active = -1;
	}
	return tick;
}

Swapchain::Status Swapchain::Present() {
	EXIT_IF(m_image_index >= m_render_complete.size());
	const auto         ready = m_render_complete[m_image_index];
	vk::PresentInfoKHR present {};
	present.sType              = vk::StructureType::ePresentInfoKHR;
	present.swapchainCount     = 1;
	present.pSwapchains        = &m_handle;
	present.pImageIndices      = &m_image_index;
	present.pWaitSemaphores    = &ready;
	present.waitSemaphoreCount = 1;

	vk::Result result;
	uint64_t present_qpc;
#ifdef VK_NV_LOW_LATENCY_2_EXTENSION_NAME
	SetReflexMarker(VK_LATENCY_MARKER_PRESENT_START_NV);
#endif
	if (StreamlineDlss::FgActive()) {
		StreamlineDlss::OnBeforePresent();
	}
	if (m_window.graphic_ctx.present_queue != nullptr) {
		QueueLockGuard lock(m_window.graphic_ctx.present_queue_mutex, "swapchain.cpp:present_pq");
		present_qpc = FrameReadiness::Stamp();
		result = m_window.graphic_ctx.present_queue.presentKHR(&present);
	} else {
		CommandRecorder::SyncQueue(); // before the queue lock
		QueueLockGuard lock(m_window.graphic_ctx.queue_mutex, "swapchain.cpp:1019");
		present_qpc = FrameReadiness::Stamp();
		result = m_window.graphic_ctx.queue.presentKHR(&present);
	}
#ifdef VK_NV_LOW_LATENCY_2_EXTENSION_NAME
	SetReflexMarker(VK_LATENCY_MARKER_PRESENT_END_NV);
#endif
	if ((result == vk::Result::eSuccess || result == vk::Result::eSuboptimalKHR) &&
	    StreamlineDlss::FgActive()) {
		StreamlineDlss::OnAfterPresent();
	}
	if (present_qpc != 0) {
		FrameReadiness::Record({"present", FrameReadiness::present_id, present_qpc, 0, 0, 0, 0,
		                        static_cast<int>(result)});
	}
	switch (result) {
		case vk::Result::eSuccess: break;
		case vk::Result::eSuboptimalKHR:
			LOGF("vkQueuePresentKHR returned vk::Result::eSuboptimalKHR\n");
			return Status::Recreate;
		case vk::Result::eErrorOutOfDateKHR:
			LOGF("vkQueuePresentKHR returned vk::Result::eErrorOutOfDateKHR\n");
			return Status::Recreate;
		case vk::Result::eErrorSurfaceLostKHR:
			LOGF("vkQueuePresentKHR returned vk::Result::eErrorSurfaceLostKHR\n");
			return Status::SurfaceLost;
		default: EXIT("vkQueuePresentKHR failed: %s\n", vk::to_string(result).c_str());
	}
	m_frame_index = (m_frame_index + 1u) % static_cast<uint32_t>(m_images.size());
	return Status::Success;
}

Presenter::Presenter(WindowContext& window): m_impl(std::make_unique<Impl>(window)) {}

Presenter::~Presenter() = default;

Presenter::Frame& Presenter::PrepareFrame(CommandBuffer& buffer, const ImageInfo& info, bool hdr,
                                          bool headset) {
	KYTY_PROFILER_FUNCTION();
	EXIT_IF(buffer.IsInvalid());
	auto frame_format = info.pixel_format;
	switch (frame_format) {
		case vk::Format::eR8G8B8A8Srgb: frame_format = vk::Format::eR8G8B8A8Unorm; break;
		case vk::Format::eB8G8R8A8Srgb: frame_format = vk::Format::eB8G8R8A8Unorm; break;
		default: break;
	}
	auto* frame = m_impl->frames.Acquire({info.extent.width, info.extent.height}, frame_format);
	frame->hdr   = hdr;
	frame->blank = false;
	Common::LockGuard render_lock(m_impl->renderer.GetMutex());
	auto&             image = m_impl->ResolveSurface(info);
	if (image.backing.format == vk::Format::eUndefined) {
		EXIT("unsupported presentation source, image=%p\n", static_cast<const void*>(&image));
	}
	frame->Configure(m_impl->window.graphic_ctx,
	                 {image.backing.extent.width, image.backing.extent.height}, frame_format);
	if (ScaleChainTrace::Detail()) {
		std::fprintf(stderr, "SCALE_PREPARED guest=%#llx:%ux%u backing=%ux%u prepared=%ux%u fmt=%u\n",
		             static_cast<unsigned long long>(info.data.address), info.extent.width, info.extent.height,
		             image.backing.extent.width, image.backing.extent.height, frame->image.extent.width,
		             frame->image.extent.height, static_cast<uint32_t>(frame_format));
	}
	frame->CopyFrom(buffer, image);
    if (ShadowProbe::active)ShadowProbe::copy(m_impl->window.graphic_ctx,buffer.Handle(),image,"final");
	frame->producer_tick = m_impl->renderer.GetCommandScheduler().CurrentTick();
	frame->flip_id = Common::R3Diag::GetCounters().active_flip_id.fetch_add(1, std::memory_order_release) + 1u;
	Common::R3Diag::GetCounters().unique_flips.fetch_add(1, std::memory_order_relaxed);
	const auto present_frame = DebugPresentCount().fetch_add(1) + 1;
	Common::AdoptEventGuard::OnFramePresented(present_frame);
    ShadowProbe::tick(m_impl->window.graphic_ctx,m_impl->renderer.GetCommandScheduler(),present_frame,frame->flip_id);
    GateSeq::tick(m_impl->window.graphic_ctx,m_impl->renderer.GetCommandScheduler(),buffer.Handle(),image,present_frame,frame->flip_id);
	TraceFrameTime(present_frame);
	SyncTimeline::NoteFrame(DebugPresentCount().load()); // KYTY_TRACE_SYNC_TIMELINE
	Common::StartupTrace::NoteFrame(DebugPresentCount().load()); // KYTY_TRACE_STARTUP
	if (DebugRtEnabled()) {
		// Same numbering as the window title (blank frames included, first frame = 1).
		const auto      n            = DebugPresentCount().load();
		const char*     dir          = Common::EnvRead::FrameDir();
		DebugReadSamples(m_impl->window.graphic_ctx);
		std::vector<DebugRtRecord>                    records;
		std::vector<std::pair<std::string, uint32_t>> zero_draws;
		std::vector<DebugCsRecord>                    cs_records;
		{
			std::scoped_lock lock(DebugRtMutex());
			records.swap(DebugRtFrame());
			zero_draws.swap(DebugZeroDraws());
			cs_records.swap(DebugCsFrame());
		}
		bool triggered = false;
		if (DebugCaptureFrame().exchange(false)) {
			triggered = true;
		} else if (const char* trigger = DebugRtTriggerPath(); trigger != nullptr) {
			if (FILE* file = std::fopen(trigger, "rb")) {
				std::fclose(file);
				std::remove(trigger);
				// Capture the whole next frame (compute outputs too), then dump at its present.
				DebugCaptureIndex() = 0;
				DebugCaptureFrame() = true;
			}
		}
		// KYTY_TRACE_RT_DUMP_TIMES: the listed second that has just passed (one dump per second listed).
		static size_t next_time = 0;
		int64_t       due_time  = -1;
		if (const auto& times = DebugRtDumpTimes(); next_time < times.size()) {
			const double age = Common::StartupTrace::ProcessAge();
			while (next_time < times.size() && age >= static_cast<double>(times[next_time])) {
				due_time = times[next_time++];
			}
			if (due_time >= 0) {
				std::fprintf(stderr, "RT_DUMP_TIME t=%lld frame=%u age=%.2f\n", static_cast<long long>(due_time), n,
				             age);
			}
		}
		// The next frames record their draws and dispatches for the dump (DebugRtCollecting) only when one of them
		// may be dumped: a captured frame, a listed second less than 2 s away, a listed frame number up to 3 ahead.
		{
			bool        collect = DebugCaptureFrame().load();
			const auto& times   = DebugRtDumpTimes();
			if (next_time < times.size() &&
			    static_cast<double>(times[next_time]) - Common::StartupTrace::ProcessAge() <= 2.0) {
				collect = true;
			}
			for (const auto frame: DebugRtDumpFrames()) {
				if (frame > n && frame <= n + 3u) collect = true;
			}
			DebugRtCollect().store(collect, std::memory_order_relaxed);
		}
		if (triggered || due_time >= 0 || std::ranges::find(DebugRtDumpFrames(), n) != DebugRtDumpFrames().end()) {
			auto& graphics = m_impl->window.graphic_ctx;
			auto& cache    = m_impl->renderer.GetTextureCache();
			if (dir != nullptr) {
				DebugQueueFullDump(graphics, buffer.Handle(), image,
				                   std::string(dir) + (due_time >= 0 ? "/rttime" + std::to_string(due_time)
				                                                     : "/rtframe" + std::to_string(n)) +
				                       "_presented",
				                   false);
			}
			for (size_t r = 0; r < records.size(); ++r) {
				const auto& record = records[r];
				std::string shaders;
				for (size_t k = 0; k < record.shaders.size(); ++k) {
					const auto& [vs, ps] = record.shaders[k];
					char text[48];
					std::snprintf(text, sizeof(text), " %016llx/%016llx", static_cast<unsigned long long>(vs),
					              static_cast<unsigned long long>(ps));
					shaders += " [" + (k < record.markers.size() ? record.markers[k] : std::string("-")) + "]";
					shaders += text;
				}
				std::fprintf(stderr, "RT_DUMP frame=%u rt=%zu addr=0x%llx extent=%ux%u depth=%d draws=%u vs/ps:%s\n", n,
				             r, static_cast<unsigned long long>(record.address), record.width, record.height,
				             record.depth ? 1 : 0, record.draws, shaders.c_str());
				if (dir == nullptr || (!triggered && std::getenv("KYTY_TRACE_RT_DUMP_PRESENTED_ONLY") != nullptr)) {
					continue;
				}
				for (auto* alias: cache.DebugImagesAt(record.address)) {
					if (alias->backing.extent.width != record.width || alias->backing.extent.height != record.height) {
						continue;
					}
					char name[96];
					std::snprintf(name, sizeof(name), "/rtframe%u_rt%02zu_%llx", n, r,
					              static_cast<unsigned long long>(record.address));
					DebugQueueFullDump(graphics, buffer.Handle(), *alias, std::string(dir) + name);
				}
			}
			for (const auto& cs: cs_records) {
				std::fprintf(stderr, "RT_CS frame=%u marker=[%s] hash=0x%016llx count=%u writes:%s reads:%s\n", n,
				             cs.marker.c_str(), static_cast<unsigned long long>(cs.hash), cs.count, cs.writes.c_str(),
				             cs.reads.c_str());
			}
			for (const auto& [path, count]: zero_draws) {
				std::fprintf(stderr, "RT_ZERO frame=%u marker=[%s] zero_instance_draws=%u\n", n, path.c_str(), count);
			}
			std::fflush(stderr);
		}
	}
	// KYTY_TRACE_PROXY_COUNTS alone (renderCompute.cpp): its buffer dumps are written at each present.
	static const bool proxy_counts_only = Common::EnvRead::ProxyCounts() &&
	                                      !Common::EnvRead::Flips() && !DebugRtEnabled();
	static const bool memory_probe_args = std::getenv("KYTY_MEMORY_PROBE_ARGS") != nullptr;
	if (proxy_counts_only || memory_probe_args) DebugReadSamples(m_impl->window.graphic_ctx);
	if (Common::EnvRead::Flips()) {
		static uint32_t presented = 0;
		const auto n = presented++;
		// Samples queued at the previous point are read one frame later.
		DebugReadSamples(m_impl->window.graphic_ctx);
		// Inside the trace window (KYTY_TRACE_STENCIL_TRIGGER) every presented frame is dumped too.
		if (n == 3u || n == 10u || n % 30u == 0u || DebugStencilWindow() || DebugFrameRange()) {
			DebugArm().fetch_add(1);
			auto& graphics = m_impl->window.graphic_ctx;
			DebugQueueSample(graphics, buffer.Handle(), image, "frame" + std::to_string(n) + " presented");
			if (const char* dir = Common::EnvRead::FrameDir(); dir != nullptr) {
				DebugQueueFullDump(graphics, buffer.Handle(), image,
				                   std::string(dir) + "/frame" + std::to_string(n));
			}
		}
	}
	if (headset) {
		// The frame holds the raw display-encoded pixels the headset needs.
		frame->Transit(buffer.Handle(), vk::ImageLayout::eTransferSrcOptimal,
		               vk::AccessFlagBits2::eTransferRead);
		Vr::OpenXrQueueEyeSource(buffer, frame->image);
	}
	return *frame;
}

// KYTY_TRACE_FRAMETIME=1 (diagnostic): one "FRAMETIME frame=<n> ms=<time since the previous present>"
// line per presented frame, for frame-time percentiles (scripts/analysis/frametime.py).
#if defined(KYTY_PGO_GENERATE)
extern "C" void __llvm_profile_reset_counters(void);
extern "C" void __llvm_profile_set_filename(const char* path);
extern "C" int __llvm_profile_dump(void);

__attribute__((no_profile_instrument_function))
static void CaptureTrainingProfile(uint32_t frame) {
	static const char* const start_file = std::getenv("KYTY_PGO_START_FILE");
	static const char* const output_path = std::getenv("LLVM_PROFILE_FILE");
	constexpr uint32_t training_frames = 720;
	static uint32_t start_frame = 0;
	static bool finished = false;
	if (finished || start_file == nullptr || output_path == nullptr || output_path[0] == '\0') return;
	if (start_frame == 0) {
		if (frame % 8 != 0) return;
		auto* trigger = std::fopen(start_file, "rb");
		if (trigger == nullptr) return;
		std::fclose(trigger);
		start_frame = frame;
		__llvm_profile_set_filename(output_path);
		__llvm_profile_reset_counters();
		std::fprintf(stderr, "PGO_PROFILE_RESET frame=%u end=%u\n", frame, frame + training_frames);
		std::fflush(stderr);
	}
	if (frame == start_frame + training_frames) {
		finished = true;
		// dump writes the current data and prevents a second write on process exit.
		const int result = __llvm_profile_dump();
		std::fprintf(stderr, "PGO_PROFILE_WRITTEN frame=%u result=%d\n", frame, result);
		std::fflush(stderr);
	}
}
#endif

static void TraceFrameTime(uint32_t frame) {
#if defined(KYTY_PGO_GENERATE)
	CaptureTrainingProfile(frame);
#endif
	static const bool on = [] {
		const char* value = std::getenv("KYTY_TRACE_FRAMETIME");
		return value != nullptr && value[0] == '1';
	}();
	static const bool summary = [] {
		const char* v = std::getenv("KYTY_BASIC_FRAME_STATS");
		return v && v[0] == '1';
	}();
	if (!on && !summary) return;
	const auto now = std::chrono::steady_clock::now();
	static thread_local auto last = now;
	const double ms = std::chrono::duration<double, std::milli>(now - last).count();
	last = now;
	if (summary && ms > 0) {
		static thread_local double elapsed = 0, peak = 0;
		static thread_local unsigned frames = 0, stalls = 0;
		++frames;
		elapsed += ms;
		peak = std::max(peak, ms);
		if (ms >= 100.0) ++stalls;
		if (elapsed >= 5000.0) {
			std::fprintf(stderr, "FRAME_STATS frame=%u count=%u fps=%.2f mean_ms=%.3f max_ms=%.3f ge100=%u\n",
			             frame, frames, 1000.0 * frames / elapsed, elapsed / frames, peak, stalls);
			elapsed = peak = 0;
			frames = stalls = 0;
		}
	}
	if (!on) return;
	std::fprintf(stderr, "FRAMETIME frame=%u ms=%.1f\n", frame, ms);
	Common::SlowFrame::Report(frame, ms); // KYTY_TRACE_SLOW_FRAMES
}

Presenter::Frame& Presenter::PrepareBlankFrame(uint32_t width, uint32_t height, bool opaque,
                                               CommandBuffer* producer) {
	KYTY_PROFILER_FUNCTION();
	auto              format = m_impl->frames.GetFormat();
	auto*             frame  = m_impl->frames.Acquire({width, height}, format);
	frame->hdr   = false;
	frame->blank = true;
	// The renderer lock stays in presentation (upstream d58aefde4 removed it): it also orders the present scheduler
	// below with Impl::Present, which takes it under present_mutex, so this path must not take present_mutex inside it.
	Common::LockGuard render_lock(m_impl->renderer.GetMutex());
	const auto present_frame = DebugPresentCount().fetch_add(1) + 1;
	Common::AdoptEventGuard::OnFramePresented(present_frame);
	TraceFrameTime(present_frame);
	SyncTimeline::NoteFrame(DebugPresentCount().load()); // KYTY_TRACE_SYNC_TIMELINE
	frame->Configure(m_impl->window.graphic_ctx, {width, height}, format);
	vk::ClearColorValue clear {};
	clear.float32[3] = opaque ? 1.0f : 0.0f;
	if (producer != nullptr) {
		EXIT_IF(producer->IsInvalid());
		frame->Clear(*producer, clear);
		frame->producer_tick = m_impl->renderer.GetCommandScheduler().CurrentTick();
	} else {
		frame->producer_tick = 0;
		Common::LockGuard ps_lock(m_impl->present_scheduler_mutex);
		auto& command = m_impl->present_scheduler.BeginCommand();
		frame->Clear(command, clear);
		frame->present_tick = m_impl->present_scheduler.Submit();
	}
	return *frame;
}

bool Presenter::PresentLastFrame() {
	Common::LockGuard lock(m_impl->present_mutex);
	if (m_impl->layers[0].frame == nullptr && m_impl->layers[1].frame == nullptr) {
		return false;
	}
	m_impl->Present();
	return true;
}

bool Presenter::IsGuestPaused() const noexcept {
	return m_impl->window.loop.paused.load(std::memory_order_acquire);
}

bool Presenter::IsHdrSupported() const noexcept {
	return m_impl->swapchain.IsHdrSupported();
}

bool Presenter::NeedsSystemOverlayRefresh() const noexcept {
	const auto visual = GetSystemOverlayVisualState();
	return visual.active ||
	       visual.revision != m_impl->presented_overlay_revision.load(std::memory_order_acquire);
}

RenderContext& Presenter::Renderer() const noexcept {
	return m_impl->renderer;
}

void Presenter::Present(Frame& frame) {
	const Layer layer {&frame, 0, false};
	Present(std::span(&layer, 1));
}

void Presenter::Present(std::span<const Layer> layers) {
	Common::LockGuard lock(m_impl->present_mutex);
	for (const auto& layer: layers) {
		EXIT_IF(layer.bus < 0 || layer.bus >= static_cast<int>(m_impl->layers.size()));
		m_impl->frames.ValidateForPresent(layer.frame);
		auto& previous = m_impl->layers[layer.bus];
		if (previous.frame != nullptr) {
			m_impl->frames.Release(previous.frame);
		}
		previous = layer;
	}
	m_impl->Present();
}

void Presenter::ClearLayer(int bus) {
	if (static_cast<size_t>(bus) >= m_impl->layers.size()) {
		return;
	}
	Common::LockGuard lock(m_impl->present_mutex);
	auto& layer = m_impl->layers[bus];
	if (layer.frame != nullptr) {
		m_impl->frames.Release(layer.frame);
		layer = {};
	}
}

void Presenter::Impl::Present() {
	KYTY_PROFILER_FUNCTION();
	const uint64_t r3_present_begin_qpc = (Common::R3Diag::FrameEnabled() || Common::R3Diag::FlowEnabled())
	                                          ? Common::R3Diag::NowQpc()
	                                          : 0ull;
	window.graphic_ctx.presented_frames.fetch_add(1, std::memory_order_relaxed);

	const auto overlay_visual = GetSystemOverlayVisualState();
	// Keep black/blank flips in the current color space; only real main-bus frames switch it.
	const auto* main_frame = layers[0].frame;
	const bool hdr_changed = main_frame != nullptr && !main_frame->blank &&
	                         swapchain.SetHdr(main_frame->hdr);
	// Some window systems keep presenting an old swapchain after a resize.
	if (hdr_changed || swapchain.NeedsResize()) {
		RecoverSwapchain(Swapchain::Status::Recreate);
	}
	for (uint32_t attempt = 0; attempt < 2; attempt++) {
		auto status = [&] {
			KYTY_PROFILER_BLOCK("Present::Acquire");
			return swapchain.AcquireNextImage(present_scheduler);
		}();
		if (status != Swapchain::Status::Success) {
			RecoverSwapchain(status);
			continue;
		}
		{
			// The renderer lock stays here (upstream d58aefde4 dropped it from presentation and relies on present_mutex
			// and queue_mutex only); our renderer and KYTY_TRACE_PERF render_lock statistics keep it unless
			// KYTY_PERF_PRESENT_UNLOCK_RENDER=1 and no overlay draw is requested.
			const bool sw_lamp=ShadowWatch::visible();
            const bool need_render_lock =
			    !PresentUnlockRenderEnabled() || overlay_visual.active || sw_lamp || PerformanceOverlayEnabled();
			std::optional<Common::LockGuard> render_lock_holder;
			const auto lock_start = std::chrono::steady_clock::now(); // KYTY_TRACE_PERF: RenderLockStats
			if (need_render_lock) {
				KYTY_PROFILER_BLOCK("Present::RenderLock");
				render_lock_holder.emplace(renderer.GetMutex());
			}
			Common::LockGuard ps_lock(present_scheduler_mutex);
			const auto lock_got = std::chrono::steady_clock::now();
			KYTY_PROFILER_BLOCK("Present::RecordSubmit");
			auto&             command = present_scheduler.BeginCommand();
			// The performance panel (F2) is drawn by the same pass.
			const bool draw_system_overlay =
			    (overlay_visual.active || sw_lamp || PerformanceOverlayEnabled()) &&
			    swapchain.PrepareSystemOverlay();
			swapchain.RecordPresentCommands(present_scheduler, command, layers[0].frame, layers[1],
			                                draw_system_overlay);
			const auto submit_start = std::chrono::steady_clock::now();
			uint64_t max_producer_tick = 0;
			for (const auto& layer: layers) {
				if (layer.frame != nullptr) {
					max_producer_tick = std::max(max_producer_tick, layer.frame->producer_tick);
				}
			}
			const auto tick = swapchain.Submit(present_scheduler, max_producer_tick);
			for (const auto& layer: layers) {
				if (layer.frame != nullptr) {
					layer.frame->present_tick = tick;
				}
			}
			{
				const auto ns = [](auto d) {
					return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(d).count());
				};
				const auto now  = std::chrono::steady_clock::now();
				auto&      st   = GetRenderLockStats();
				const auto hold = ns(now - lock_got);
				st.present_wait_ns.fetch_add(ns(lock_got - lock_start), std::memory_order_relaxed);
				st.present_hold_ns.fetch_add(hold, std::memory_order_relaxed);
				st.present_submit_ns.fetch_add(ns(now - submit_start), std::memory_order_relaxed);
				NoteMax(st.present_hold_max_ns, hold);
				st.presents.fetch_add(1, std::memory_order_relaxed);
			}
		}
		status = [&] {
			KYTY_PROFILER_BLOCK("Present::QueuePresent");
			return swapchain.Present();
		}();
		if (status != Swapchain::Status::Success) {
			RecoverSwapchain(status);
			continue;
		}

		presented_overlay_revision.store(overlay_visual.revision, std::memory_order_release);
		window.loop.presented_frames.fetch_add(1, std::memory_order_relaxed);
		{
			auto&          c         = Common::R3Diag::GetCounters();
			const bool     is_blank  = (main_frame == nullptr || main_frame->blank);
			// M01 (ASTRA-63): read the flip_id carried by the presented Frame itself instead of a racing global counter.
			const uint64_t cur_flip  =
			    (!is_blank && main_frame->flip_id != 0) ? main_frame->flip_id : c.active_flip_id.load(std::memory_order_acquire);
			const uint64_t prev_flip = is_blank ? cur_flip : c.last_presented_flip_id.exchange(cur_flip, std::memory_order_acq_rel);
			const bool     is_repeat = (!is_blank && cur_flip == prev_flip);
			if (is_blank) c.blank_presents.fetch_add(1, std::memory_order_relaxed);
			if (is_repeat) c.repeat_presents.fetch_add(1, std::memory_order_relaxed);
			const uint64_t pseq = c.present_seq.fetch_add(1, std::memory_order_relaxed) + 1u;
			if (Common::R3Diag::FrameEnabled() || Common::R3Diag::FlowEnabled()) {
				const uint64_t qpc_end = Common::R3Diag::NowQpc();
				if (Common::R3Diag::FrameEnabled()) {
					Common::R3Diag::FrameRow row {};
					row.present_id             = pseq;
					row.qpc_present            = qpc_end;
					row.active_flip_id         = cur_flip;
					row.swapchain_img          = swapchain.CurrentImageIndex();
					row.is_blank               = is_blank ? 1u : 0u;
					row.is_repeat              = is_repeat ? 1u : 0u;
					row.guest_draws_in         = c.guest_draws_in.load(std::memory_order_relaxed);
					row.host_draws_issued      = c.host_draws_issued.load(std::memory_order_relaxed);
					row.host_draws_skipped_pso = c.host_draws_skipped_pso.load(std::memory_order_relaxed);
					row.guest_dispatches_in    = c.guest_dispatches_in.load(std::memory_order_relaxed);
					row.host_dispatches_issued = c.host_dispatches_issued.load(std::memory_order_relaxed);
					row.dispatch_base_expanded = c.dispatch_base_expanded.load(std::memory_order_relaxed);
					row.host_dispatches_zero   = c.host_dispatches_skipped_zero.load(std::memory_order_relaxed);
					row.unique_flips           = c.unique_flips.load(std::memory_order_relaxed);
					row.blank_presents         = c.blank_presents.load(std::memory_order_relaxed);
					row.repeat_presents        = c.repeat_presents.load(std::memory_order_relaxed);
					Common::R3Diag::Store::Instance().RecordFrame(row);
				}
				if (Common::R3Diag::FlowEnabled()) {
					static std::atomic<uint64_t> flow_seq {0};
					Common::R3Diag::FlowRow frow {};
					frow.seq            = flow_seq.fetch_add(1, std::memory_order_relaxed) + 1u;
					frow.kind           = 1u; // present
					frow.queue          = 1u; // present
					frow.active_flip_id = cur_flip;
					frow.present_id     = pseq;
					frow.reason         = (is_blank ? 1u : 0u) | (is_repeat ? 2u : 0u);
					frow.qpc_begin      = r3_present_begin_qpc;
					frow.qpc_end        = qpc_end;
					Common::R3Diag::Store::Instance().RecordFlow(frow);
				}
			}
		}
		return;
	}
	LOGF("Vulkan presentation retry exhausted; dropping frame\n");
	Common::DebugCounters::Add(Common::DebugCounters::Counter::DroppedPresents);
}

void Presenter::Discard(Frame& frame) {
	m_impl->frames.Release(&frame);
}

WindowContext::WindowContext() = default;

} // namespace Libs::Graphics
