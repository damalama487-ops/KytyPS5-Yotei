// SPDX-License-Identifier: GPL-2.0-only
// Clean-room minimal C ABI definitions for dynamic loading of NVIDIA NGX Vulkan runtime (_nvngx.dll).
// Written from scratch using flat C entry points only (no C++ vtable dependency, zero proprietary headers or libs).

#pragma once

#include <cstddef>
#include <cstdint>

#if !defined(VULKAN_H_) && !defined(VULKAN_CORE_H_)
// Minimal ABI-compatible Vulkan typedefs for standalone host unit tests without <vulkan/vulkan.h>.
using VkInstance       = struct VkInstance_T*;
using VkPhysicalDevice = struct VkPhysicalDevice_T*;
using VkDevice         = struct VkDevice_T*;
using VkCommandBuffer  = struct VkCommandBuffer_T*;
using VkImage          = uint64_t;
using VkImageView      = uint64_t;
using VkBuffer         = uint64_t;
using VkFormat         = int32_t;
using VkFlags          = uint32_t;

struct VkImageSubresourceRange {
	VkFlags  aspectMask;
	uint32_t baseMipLevel;
	uint32_t levelCount;
	uint32_t baseArrayLayer;
	uint32_t layerCount;
};

struct VkExtensionProperties {
	char     extensionName[256];
	uint32_t specVersion;
};
#endif

namespace Libs::Graphics::Dlss::Abi {

// Calling convention for NGX C exports on x86_64 Windows is standard __cdecl.
#if defined(_WIN32)
#define KYTY_NGX_CALL __cdecl
#else
#define KYTY_NGX_CALL
#endif

using NgxResult = uint32_t;

inline constexpr NgxResult kNgxResultSuccess          = 0x00000001u;
inline constexpr NgxResult kNgxResultFail             = 0xBAD00000u;
inline constexpr NgxResult kNgxResultFeatureNotFound  = 0xBAD00001u;
inline constexpr NgxResult kNgxResultInvalidParam     = 0xBAD00004u;
inline constexpr NgxResult kNgxResultOutOfDate        = 0xBAD0000Au;

inline constexpr bool NgxSucceeded(NgxResult r) noexcept {
	return (r & 0xFFF00000u) != 0xBAD00000u && r != 0u;
}

inline constexpr uint32_t kNgxVersionApi = 0x0000015u; // NGX SDK ABI revision 0x15 (1.5+)

enum class NgxFeature : uint32_t {
	SuperSampling = 1u,
};

enum class NgxPerfQuality : int32_t {
	MaxPerf          = 0,
	Balanced         = 1,
	MaxQuality       = 2,
	UltraPerformance = 3,
	UltraQuality     = 4,
	DLAA             = 5,
};

enum NgxDlssFeatureFlag : int32_t {
	kFlagNone          = 0,
	kFlagIsHDR         = 1 << 0,
	kFlagMVLowRes      = 1 << 1,
	kFlagMVJittered    = 1 << 2,
	kFlagDepthInverted = 1 << 3,
	kFlagDoSharpening  = 1 << 4,
	kFlagAutoExposure  = 1 << 5,
};

enum class NgxEngineType : int32_t {
	Custom = 0,
};

enum class NgxLoggingLevel : int32_t {
	Off     = 0,
	On      = 1,
	Verbose = 2,
};

enum class NgxAppIdType : uint32_t {
	ApplicationId = 0u,
	ProjectId     = 1u,
};

enum class NgxResourceType : int32_t {
	ImageView = 0,
	Buffer    = 1,
};

struct NgxHandle {
	uint32_t id = 0;
};

struct NgxOpaqueD3D11Resource;
struct NgxOpaqueD3D12Resource;

// Clean-room C++ abstract interface matching the MSVC x64 vtable layout of NGX parameters.
// Real _nvngx.dll does NOT export flat NVSDK_NGX_Parameter_Set*/Get* symbols; callers invoke virtual methods.
struct NgxParameter {
	virtual void      Set(const char* name, unsigned long long value) = 0;
	virtual void      Set(const char* name, float value) = 0;
	virtual void      Set(const char* name, double value) = 0;
	virtual void      Set(const char* name, unsigned int value) = 0;
	virtual void      Set(const char* name, int value) = 0;
	virtual void      Set(const char* name, NgxOpaqueD3D11Resource* value) = 0;
	virtual void      Set(const char* name, NgxOpaqueD3D12Resource* value) = 0;
	virtual void      Set(const char* name, void* value) = 0;

	virtual NgxResult Get(const char* name, unsigned long long* outValue) = 0;
	virtual NgxResult Get(const char* name, float* outValue) = 0;
	virtual NgxResult Get(const char* name, double* outValue) = 0;
	virtual NgxResult Get(const char* name, unsigned int* outValue) = 0;
	virtual NgxResult Get(const char* name, int* outValue) = 0;
	virtual NgxResult Get(const char* name, NgxOpaqueD3D11Resource** outValue) = 0;
	virtual NgxResult Get(const char* name, NgxOpaqueD3D12Resource** outValue) = 0;
	virtual NgxResult Get(const char* name, void** outValue) = 0;

	virtual void      Reset() = 0;
};

using PfnNgxLogCallback = void(KYTY_NGX_CALL*)(const char* message, NgxLoggingLevel level, NgxFeature source);

struct NgxLoggingInfo {
	PfnNgxLogCallback callback            = nullptr;
	NgxLoggingLevel   minLevel            = NgxLoggingLevel::Off;
	bool              disableOtherLogging = true;
};

struct NgxPathListInfo {
	const wchar_t* const* path       = nullptr;
	unsigned int          length     = 0;
};

struct NgxFeatureCommonInfo {
	NgxPathListInfo pathListInfo {};
	void*           internalData = nullptr;
	NgxLoggingInfo  loggingInfo {};
};

struct NgxProjectIdDescription {
	const char*   projectId     = nullptr;
	NgxEngineType engineType    = NgxEngineType::Custom;
	const char*   engineVersion = nullptr;
};

struct NgxApplicationIdentifier {
	NgxAppIdType identifierType = NgxAppIdType::ApplicationId;
	union {
		NgxProjectIdDescription projectDesc;
		uint64_t                applicationId;
	} v {};
};

struct NgxFeatureDiscoveryInfo {
	uint32_t                    sdkVersion          = kNgxVersionApi;
	NgxFeature                  featureId           = NgxFeature::SuperSampling;
	NgxApplicationIdentifier    identifier {};
	const wchar_t*              applicationDataPath = nullptr;
	const NgxFeatureCommonInfo* featureInfo         = nullptr;
};

struct NgxImageViewInfoVk {
	VkImageView             imageView        = {};
	VkImage                 image            = {};
	VkImageSubresourceRange subresourceRange = {};
	VkFormat                format           = {};
	uint32_t                width            = 0;
	uint32_t                height           = 0;
};

struct NgxBufferInfoVk {
	VkBuffer buffer      = {};
	uint32_t sizeInBytes = 0;
};

struct NgxResourceVk {
	union {
		NgxImageViewInfoVk imageViewInfo;
		NgxBufferInfoVk    bufferInfo;
	} resource {};
	NgxResourceType type      = NgxResourceType::ImageView;
	bool            readWrite = false;
};

// Standard NGX parameter keys (ASCII C strings defined by the NGX C ABI).
inline constexpr const char* kParamWidth                        = "Width";
inline constexpr const char* kParamHeight                       = "Height";
inline constexpr const char* kParamOutWidth                     = "OutWidth";
inline constexpr const char* kParamOutHeight                    = "OutHeight";
inline constexpr const char* kParamPerfQualityValue             = "PerfQualityValue";
inline constexpr const char* kParamDlssCreateFlags              = "DLSS.Feature.Create.Flags";
inline constexpr const char* kParamCreationNodeMask             = "CreationNodeMask";
inline constexpr const char* kParamVisibilityNodeMask           = "VisibilityNodeMask";
inline constexpr const char* kParamColor                        = "Color";
inline constexpr const char* kParamOutput                       = "Output";
inline constexpr const char* kParamDepth                        = "Depth";
inline constexpr const char* kParamMotionVectors                = "MotionVectors";
inline constexpr const char* kParamJitterOffsetX                = "Jitter.Offset.X";
inline constexpr const char* kParamJitterOffsetY                = "Jitter.Offset.Y";
inline constexpr const char* kParamMVScaleX                     = "MV.Scale.X";
inline constexpr const char* kParamMVScaleY                     = "MV.Scale.Y";
inline constexpr const char* kParamReset                        = "Reset";
inline constexpr const char* kParamSharpness                    = "Sharpness";
inline constexpr const char* kParamPreExposure                  = "DLSS.Pre.Exposure";
inline constexpr const char* kParamRenderSubrectWidth           = "DLSS.Render.Subrect.Dimensions.Width";
inline constexpr const char* kParamRenderSubrectHeight          = "DLSS.Render.Subrect.Dimensions.Height";
inline constexpr const char* kParamColorSubrectBaseX            = "DLSS.Input.Color.Subrect.Base.X";
inline constexpr const char* kParamColorSubrectBaseY            = "DLSS.Input.Color.Subrect.Base.Y";
inline constexpr const char* kParamDepthSubrectBaseX            = "DLSS.Input.Depth.Subrect.Base.X";
inline constexpr const char* kParamDepthSubrectBaseY            = "DLSS.Input.Depth.Subrect.Base.Y";
inline constexpr const char* kParamMVSubrectBaseX               = "DLSS.Input.MV.Subrect.Base.X";
inline constexpr const char* kParamMVSubrectBaseY               = "DLSS.Input.MV.Subrect.Base.Y";
inline constexpr const char* kParamOutSubrectBaseX              = "DLSS.Output.Subrect.Base.X";
inline constexpr const char* kParamOutSubrectBaseY              = "DLSS.Output.Subrect.Base.Y";
inline constexpr const char* kParamSuperSamplingAvailable       = "SuperSampling.Available";
inline constexpr const char* kParamSuperSamplingFeatureInitRes  = "SuperSampling.FeatureInitResult";
inline constexpr const char* kParamSuperSamplingNeedsDriverUpd  = "SuperSampling.NeedsUpdatedDriver";

// Flat C function pointer signatures exported by _nvngx.dll (verified against real _nvngx.dll export table).
// Note the exact argument order: sdkVersion precedes const NgxFeatureCommonInfo* featureInfo.
using PfnVkInitExt2 = NgxResult(KYTY_NGX_CALL*)(
    uint64_t appId, const wchar_t* appDataPath,
    VkInstance instance, VkPhysicalDevice physicalDevice, VkDevice device,
    void* getInstanceProcAddr, void* getDeviceProcAddr,
    uint32_t sdkVersion, const NgxFeatureCommonInfo* featureInfo);

using PfnVkInitExt = NgxResult(KYTY_NGX_CALL*)(
    uint64_t appId, const wchar_t* appDataPath,
    VkInstance instance, VkPhysicalDevice physicalDevice, VkDevice device,
    uint32_t sdkVersion, const NgxFeatureCommonInfo* featureInfo);

using PfnVkInit = NgxResult(KYTY_NGX_CALL*)(
    uint64_t appId, const wchar_t* appDataPath,
    VkInstance instance, VkPhysicalDevice physicalDevice, VkDevice device,
    uint32_t sdkVersion);

using PfnVkShutdown1 = NgxResult(KYTY_NGX_CALL*)(VkDevice device);
using PfnVkShutdown  = NgxResult(KYTY_NGX_CALL*)();

using PfnVkGetCapabilityParameters = NgxResult(KYTY_NGX_CALL*)(NgxParameter** outParams);
using PfnVkAllocateParameters      = NgxResult(KYTY_NGX_CALL*)(NgxParameter** outParams);
using PfnVkDestroyParameters       = NgxResult(KYTY_NGX_CALL*)(NgxParameter* params);

using PfnVkCreateFeature1 = NgxResult(KYTY_NGX_CALL*)(
    VkDevice device, VkCommandBuffer cmdBuf, NgxFeature featureId, NgxParameter* params, NgxHandle** outHandle);

using PfnVkCreateFeature = NgxResult(KYTY_NGX_CALL*)(
    VkCommandBuffer cmdBuf, NgxFeature featureId, NgxParameter* params, NgxHandle** outHandle);

using PfnVkReleaseFeature = NgxResult(KYTY_NGX_CALL*)(NgxHandle* handle);

using PfnVkEvaluateFeature = NgxResult(KYTY_NGX_CALL*)(
    VkCommandBuffer cmdBuf, const NgxHandle* handle, const NgxParameter* params, void* progressCallback);

using PfnVkGetFeatureInstanceExtReqs = NgxResult(KYTY_NGX_CALL*)(
    const NgxFeatureDiscoveryInfo* discoveryInfo, uint32_t* outCount, VkExtensionProperties** outProps);

using PfnVkGetFeatureDeviceExtReqs = NgxResult(KYTY_NGX_CALL*)(
    VkInstance instance, VkPhysicalDevice physicalDevice,
    const NgxFeatureDiscoveryInfo* discoveryInfo, uint32_t* outCount, VkExtensionProperties** outProps);

using PfnVkRequiredExtensions = NgxResult(KYTY_NGX_CALL*)(
    uint32_t* outInstanceExtCount, const char*** outInstanceExts,
    uint32_t* outDeviceExtCount, const char*** outDeviceExts);

struct NgxExportTable {
	PfnVkInitExt2                   vkInitExt2                   = nullptr;
	PfnVkInitExt                    vkInitExt                    = nullptr;
	PfnVkInit                       vkInit                       = nullptr;
	PfnVkShutdown1                  vkShutdown1                  = nullptr;
	PfnVkShutdown                   vkShutdown                   = nullptr;
	PfnVkGetCapabilityParameters    vkGetCapabilityParameters    = nullptr;
	PfnVkAllocateParameters         vkAllocateParameters         = nullptr;
	PfnVkDestroyParameters          vkDestroyParameters          = nullptr;
	PfnVkCreateFeature1             vkCreateFeature1             = nullptr;
	PfnVkCreateFeature              vkCreateFeature              = nullptr;
	PfnVkReleaseFeature             vkReleaseFeature             = nullptr;
	PfnVkEvaluateFeature            vkEvaluateFeature            = nullptr;
	PfnVkGetFeatureInstanceExtReqs  vkGetInstanceExtReqs         = nullptr;
	PfnVkGetFeatureDeviceExtReqs    vkGetDeviceExtReqs           = nullptr;
	PfnVkRequiredExtensions         vkRequiredExtensions         = nullptr;

	[[nodiscard]] bool HasMinimumRequiredExports() const noexcept {
		const bool hasInit     = (vkInitExt2 != nullptr) || (vkInitExt != nullptr) || (vkInit != nullptr);
		const bool hasShutdown = (vkShutdown1 != nullptr) || (vkShutdown != nullptr);
		const bool hasParams   = ((vkGetCapabilityParameters != nullptr) || (vkAllocateParameters != nullptr)) &&
		                         (vkDestroyParameters != nullptr);
		const bool hasFeature  = ((vkCreateFeature1 != nullptr) || (vkCreateFeature != nullptr)) &&
		                         (vkReleaseFeature != nullptr) && (vkEvaluateFeature != nullptr);
		return hasInit && hasShutdown && hasParams && hasFeature;
	}
};

} // namespace Libs::Graphics::Dlss::Abi
