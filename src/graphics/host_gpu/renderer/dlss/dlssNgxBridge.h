// SPDX-License-Identifier: GPL-2.0-only
// Modified 2026-12-20: DLFAIL DispatchOutcome for full bindings/layout/history recovery on NGX failure (GPL-2.0-only).
// KyTy integration facade for the GPL-2.0 clean NVIDIA NGX DLSS Super Resolution bridge.
// When KYTY_ENABLE_DLSS_NGX is not defined (OFF), compiles to zero-overhead inline stubs.

#pragma once

#include "graphics/host_gpu/vulkanCommon.h"

#include <cstdint>
#include <vector>

namespace Libs::Graphics {
class CommandBuffer;
class RenderContext;
struct PreparedBindings;
} // namespace Libs::Graphics

namespace Libs::Graphics::Dlss {

enum class DispatchOutcome : uint8_t {
	NotHandled            = 0,
	Handled               = 1,
	FallbackRestoreNeeded = 2,
};

#if defined(KYTY_ENABLE_DLSS_NGX)

void AppendInstanceExtensions(std::vector<const char*>&                   required,
                              const std::vector<vk::ExtensionProperties>& available);

void AppendDeviceExtensions(vk::Instance instance, vk::PhysicalDevice physical_device,
                            uint32_t vendor_id, std::vector<const char*>& device_extensions,
                            const std::vector<vk::ExtensionProperties>& available);

void Initialize(vk::Instance instance, vk::PhysicalDevice physical_device, vk::Device device);

void Shutdown(vk::Device device);

[[nodiscard]] bool WantsNgx() noexcept;

void* ReservePreInitGuard(uint64_t address, size_t size) noexcept;
void  ReleasePreInitGuard(void* guard) noexcept;

[[nodiscard]] bool ShouldSkipComputeBeforeBindings(uint64_t shader_hash) noexcept;

[[nodiscard]] DispatchOutcome TryHandleComputeDispatch(RenderContext& context, CommandBuffer& buffer,
                                                       vk::CommandBuffer vk_buffer, uint64_t shader_hash,
                                                       const PreparedBindings& bindings);

#else

inline void AppendInstanceExtensions(std::vector<const char*>&,
                                     const std::vector<vk::ExtensionProperties>&) noexcept {}

inline void AppendDeviceExtensions(vk::Instance, vk::PhysicalDevice, uint32_t,
                                   std::vector<const char*>&,
                                   const std::vector<vk::ExtensionProperties>&) noexcept {}

inline void Initialize(vk::Instance, vk::PhysicalDevice, vk::Device) noexcept {}

inline void Shutdown(vk::Device) noexcept {}

[[nodiscard]] constexpr bool WantsNgx() noexcept {
	return false;
}

inline void* ReservePreInitGuard(uint64_t, size_t) noexcept {
	return nullptr;
}

inline void ReleasePreInitGuard(void*) noexcept {}

[[nodiscard]] constexpr bool ShouldSkipComputeBeforeBindings(uint64_t) noexcept {
	return false;
}

[[nodiscard]] inline DispatchOutcome TryHandleComputeDispatch(RenderContext&, CommandBuffer&,
                                                              vk::CommandBuffer, uint64_t,
                                                              const PreparedBindings&) noexcept {
	return DispatchOutcome::NotHandled;
}

#endif

} // namespace Libs::Graphics::Dlss
