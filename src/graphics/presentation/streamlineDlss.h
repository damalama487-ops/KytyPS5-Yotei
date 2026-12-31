// SPDX-License-Identifier: GPL-2.0-only
// KyTy integration facade for optional user-supplied NVIDIA Streamline v2.14.16
// (DLSS Frame Generation + DLSS Super Resolution + Streamline Reflex/PCL)
// and state coordination with native Vulkan VK_NV_low_latency2 Reflex.
// Zero proprietary NVIDIA headers, static libs, DLLs, or auto-downloaders are included.

#ifndef KYTY_GRAPHICS_PRESENTATION_STREAMLINE_DLSS_H_
#define KYTY_GRAPHICS_PRESENTATION_STREAMLINE_DLSS_H_

#include "graphics/host_gpu/graphicContext.h"
#include "graphics/presentation/streamlineDlssCore.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Libs::Graphics::StreamlineDlss {

using Fsr3Constants = Core::Fsr3Constants;

struct SceneAttachment {
	vk::Image           image  = nullptr;
	vk::ImageView       view   = nullptr;
	vk::Format          format = vk::Format::eUndefined;
	vk::ImageLayout     layout = vk::ImageLayout::eUndefined;
	vk::ImageUsageFlags usage  = {};
	uint32_t            width  = 0;
	uint32_t            height = 0;
};

// Environment / runtime queries.
[[nodiscard]] bool        FgRequested() noexcept;
[[nodiscard]] bool        SrRequested() noexcept;
[[nodiscard]] bool        Requested() noexcept;
[[nodiscard]] bool        IsInitialized() noexcept;
[[nodiscard]] bool        FgActive() noexcept;
[[nodiscard]] bool        SrActive() noexcept;
[[nodiscard]] bool        Active() noexcept;
[[nodiscard]] uint32_t    RequestedNativeReflexMode() noexcept;
[[nodiscard]] bool        NativeReflexActive() noexcept;
void                      SetNativeReflexActive(bool active) noexcept;
[[nodiscard]] const char* SrModeName() noexcept;
[[nodiscard]] uint32_t    TargetMultiplier() noexcept;
[[nodiscard]] std::string ResolvedDirectory();

struct OverlayStats {
	bool        active          = false; // DLSS Frame Generation active
	uint32_t    target_mult     = 1;
	uint32_t    presented_last  = 1;
	uint32_t    status          = 0;
	bool        has_depth       = false;
	bool        has_mvec        = false;
	uint64_t    total_presented = 0;
	double      fg_fps          = 0.0;
	bool        sr_active       = false; // DLSS Super Resolution / DLAA via Streamline active
	const char* sr_mode         = "Off";
	uint64_t    sr_evals        = 0;
	bool        reflex_active   = false;
	const char* reflex_mode     = "Off";
};
[[nodiscard]] OverlayStats GetOverlayStats() noexcept;

// Temporary VA reservation helper (works even when KYTY_ENABLE_DLSS_NGX=OFF).
void* ReservePreInitGuard(uint64_t address, size_t size) noexcept;
void  ReleasePreInitGuard(void* guard) noexcept;

// 1. Call BEFORE vkCreateInstance; if active, replaces get_instance_proc_addr with sl.interposer.dll.
bool InitBeforeVulkan(PFN_vkGetInstanceProcAddr& get_instance_proc_addr, bool force_check = false);

// 2. Append Streamline's required Vulkan instance / device extensions (deduplicated against available).
void AppendInstanceExtensions(std::vector<const char*>&                   required,
                              const std::vector<vk::ExtensionProperties>& available);
void AppendDeviceExtensions(std::vector<const char*>&                   required,
                            const std::vector<vk::ExtensionProperties>& available);

// 3. Call AFTER vkCreateDevice & VMA allocator init to verify Streamline features on the RTX GPU.
bool OnDeviceCreated(GraphicContext& ctx);

// 4. Per-frame scene inputs recorded from FSR3-PREPARE-INPUTS (0x5e221bbbc179b208).
void NoteFsr3PrepareInputs(vk::CommandBuffer cmd, const SceneAttachment& depth,
                           const SceneAttachment& mvec, const SceneAttachment& color_in,
                           const Fsr3Constants& cb);

// 4b. When Streamline DLSS SR is active, evaluate kFeatureDLSS into color_out in place of FSR3 accumulate.
// Returns true iff DLSS SR succeeded and the caller should skip the game's FSR3 accumulate dispatch.
bool TryEvaluateDlssSr(vk::CommandBuffer cmd, const SceneAttachment& color_out,
                       const SceneAttachment& color_in_fallback, const SceneAttachment& exposure,
                       const Fsr3Constants* cb_override = nullptr);

// 5. Separated Streamline Reflex/PCL & Frame Generation lifecycle hooks.
void OnBeforeAcquire();
void TagFrameForPresent(vk::CommandBuffer cmd, const SceneAttachment& backbuffer,
                        vk::Extent2D swapchain_extent);
void OnBeforeSubmit();
void OnAfterSubmit();
void OnBeforePresent();
void OnAfterPresent();

// 6. Teardown (ShutdownBeforeSwapchain before presenter.reset(); ShutdownAfterDevice before device.destroy()).
void ShutdownBeforeSwapchain();
void ShutdownAfterDevice();

// Standalone CLI diagnostic (--dlss-check): checks KYTY_STREAMLINE_DIR DLLs and RTX DLSS-G / DLSS-SR support.
int RunSelfCheck();

} // namespace Libs::Graphics::StreamlineDlss

#endif // KYTY_GRAPHICS_PRESENTATION_STREAMLINE_DLSS_H_
