// SPDX-License-Identifier: GPL-2.0-only
// Platform-independent ABI structs, DLL inspection, env parsers, and mode routing
// for optional user-supplied NVIDIA Streamline v2.14.16 (DLSS-G + DLSS SR + Reflex/PCL).
// GPL-2.0 clean: zero proprietary NVIDIA headers, libraries, DLLs, or auto-downloaders.

#pragma once

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace Libs::Graphics::StreamlineDlss::Core {

// Streamline v2.14.16 SDK version tag packed in the exact upstream format.
inline constexpr uint64_t kSdkVersion = (2ull << 48u) | (14ull << 32u) | (16ull << 16u) | 0xfedcull;

inline constexpr uint32_t kFeatureDlss   = 0u;
inline constexpr uint32_t kFeatureReflex = 3u;
inline constexpr uint32_t kFeaturePcl    = 4u;
inline constexpr uint32_t kFeatureDlssG  = 1000u;

inline constexpr uint32_t kBufDepth              = 0u;
inline constexpr uint32_t kBufMotionVectors      = 1u;
inline constexpr uint32_t kBufHudlessColor       = 2u;
inline constexpr uint32_t kBufScalingInputColor  = 3u;
inline constexpr uint32_t kBufScalingOutputColor = 4u;
inline constexpr uint32_t kBufBackbuffer         = 5u;
inline constexpr uint32_t kBufExposure           = 13u;

inline constexpr uint8_t  kResTex2d          = 0u;
inline constexpr uint32_t kLifeValidPresent  = 1u;
inline constexpr uint32_t kLifeValidEvaluate = 2u;

inline constexpr uint32_t kDlssModeOff              = 0u;
inline constexpr uint32_t kDlssModeMaxPerformance   = 1u;
inline constexpr uint32_t kDlssModeBalanced         = 2u;
inline constexpr uint32_t kDlssModeMaxQuality       = 3u;
inline constexpr uint32_t kDlssModeUltraPerformance = 4u;
inline constexpr uint32_t kDlssModeDLAA             = 6u;

inline constexpr uint8_t  kSlFalse   = 0u;
inline constexpr uint8_t  kSlTrue    = 1u;
inline constexpr uint8_t  kSlInvalid = 2u;

inline constexpr uint64_t kPrefDisableClTracking = 1ull << 0u;
inline constexpr uint64_t kPrefDisableDebugText  = 1ull << 1u;
inline constexpr uint64_t kPrefFrameBasedTagging = 1ull << 7u;

inline constexpr uint32_t kRenderApiVulkan       = 2u;
inline constexpr uint32_t kLogDefault            = 1u;
inline constexpr uint32_t kDlssgOff              = 0u;
inline constexpr uint32_t kDlssgOn               = 1u;

inline constexpr uint32_t kReflexOff             = 0u;
inline constexpr uint32_t kReflexLowLatency      = 1u;
inline constexpr uint32_t kReflexLowLatencyBoost = 2u;

// PCL marker enum values (Streamline v2.14.16 contract).
inline constexpr uint32_t kPclSimulationStart   = 0u;
inline constexpr uint32_t kPclSimulationEnd     = 1u;
inline constexpr uint32_t kPclRenderSubmitStart = 2u;
inline constexpr uint32_t kPclRenderSubmitEnd   = 3u;
inline constexpr uint32_t kPclPresentStart      = 4u;
inline constexpr uint32_t kPclPresentEnd        = 5u;

// Confirmed Ghost of Yotei FSR3 compute shader hashes (NEVER skip prepass mask or generic clear).
inline constexpr uint64_t kHashFsr3PrepassMask       = 0x7564766c31f39455ull;
inline constexpr uint64_t kHashGenericClear          = 0x2bd3cd129405f9a9ull;
inline constexpr uint64_t kHashFsr3PrepareInputs     = 0x5e221bbbc179b208ull;
inline constexpr uint64_t kHashFsr3PrepareReactivity = 0x614c27b278ad5cc6ull;
inline constexpr uint64_t kHashFsr3LumaInstability   = 0xff50b1806a3c5b3eull;
inline constexpr uint64_t kHashFsr3Accumulate        = 0xd243813a8f6fd98aull;

[[nodiscard]] constexpr bool IsProtectedNonSkipHash(uint64_t hash) noexcept {
	return hash == kHashFsr3PrepassMask || hash == kHashGenericClear;
}

// Required and optional DLLs inside the user-supplied Streamline directory.
inline constexpr std::array<const char*, 6> kRequiredFgDlls = {
    "sl.interposer.dll",
    "sl.common.dll",
    "sl.dlss_g.dll",
    "sl.reflex.dll",
    "sl.pcl.dll",
    "nvngx_dlssg.dll",
};

inline constexpr std::array<const char*, 2> kOptionalSrDlls = {
    "sl.dlss.dll",
    "nvngx_dlss.dll",
};

struct SlGuid {
	uint32_t d1;
	uint16_t d2;
	uint16_t d3;
	uint8_t  d4[8];
};

struct SlBase {
	SlBase* next          = nullptr;
	SlGuid  structType    = {};
	size_t  structVersion = 1;
};

inline constexpr SlGuid kGuidPreferences   {0x1ca10965u, 0xbf8eu, 0x432bu, {0x8d, 0xa1, 0x67, 0x16, 0xd8, 0x79, 0xfb, 0x14}};
inline constexpr SlGuid kGuidResource      {0x3a9d70cfu, 0x2418u, 0x4b72u, {0x83, 0x91, 0x13, 0xf8, 0x72, 0x1c, 0x72, 0x61}};
inline constexpr SlGuid kGuidResourceTag   {0x4c6a5aadu, 0xb445u, 0x496cu, {0x87, 0xff, 0x1a, 0xf3, 0x84, 0x5b, 0xe6, 0x53}};
inline constexpr SlGuid kGuidConstants     {0xdcd35ad7u, 0x4e4au, 0x4badu, {0xa9, 0x0c, 0xe0, 0xc4, 0x9e, 0xb2, 0x3a, 0xfe}};
inline constexpr SlGuid kGuidViewport      {0x171b6435u, 0x9b3cu, 0x4fc8u, {0x99, 0x94, 0xfb, 0xe5, 0x25, 0x69, 0xaa, 0xa4}};
inline constexpr SlGuid kGuidAdapterInfo   {0x0677315fu, 0xa746u, 0x4492u, {0x9f, 0x42, 0xcb, 0x61, 0x42, 0xc9, 0xc3, 0xd4}};
inline constexpr SlGuid kGuidFeatureReqs   {0x66714097u, 0xac6du, 0x4bc6u, {0x89, 0x15, 0x1e, 0x0f, 0x55, 0xa6, 0xb6, 0x1f}};
inline constexpr SlGuid kGuidDlssgOptions  {0xfac5f1cbu, 0x2dfdu, 0x4f36u, {0xa1, 0xe6, 0x3a, 0x9e, 0x86, 0x52, 0x56, 0xc5}};
inline constexpr SlGuid kGuidDlssgState    {0xcc8ac8e1u, 0xa179u, 0x44f5u, {0x97, 0xfa, 0xe7, 0x41, 0x12, 0xf9, 0xbc, 0x61}};
inline constexpr SlGuid kGuidReflexOptions {0xf03af81au, 0x6d0bu, 0x4902u, {0xa6, 0x51, 0xc4, 0x96, 0x5e, 0x21, 0x54, 0x34}};
inline constexpr SlGuid kGuidDlssOptions   {0x6ac826e4u, 0x4c61u, 0x4101u, {0xa9, 0x2d, 0x63, 0x8d, 0x42, 0x10, 0x57, 0xb8}};

using SlLogCb = void (*)(uint32_t type, const char* msg);

struct SlPreferences {
	SlBase          base {nullptr, kGuidPreferences, 1};
	bool            showConsole        = false;
	uint32_t        logLevel           = kLogDefault;
	const wchar_t** pathsToPlugins     = nullptr;
	uint32_t        numPathsToPlugins  = 0;
	const wchar_t*  pathToLogsAndData  = nullptr;
	void*           allocateCallback   = nullptr;
	void*           releaseCallback    = nullptr;
	SlLogCb         logMessageCallback = nullptr;
	uint64_t        flags              = kPrefDisableClTracking | kPrefDisableDebugText | kPrefFrameBasedTagging;
	const uint32_t* featuresToLoad     = nullptr;
	uint32_t        numFeaturesToLoad  = 0;
	uint32_t        applicationId      = 0;
	uint32_t        engine             = 0;
	const char*     engineVersion      = nullptr;
	const char*     projectId          = nullptr;
	uint32_t        renderAPI          = kRenderApiVulkan;
};
static_assert(sizeof(void*) == 8 && sizeof(size_t) == 8, "Streamline ABI requires 64-bit x86_64");
static_assert(offsetof(SlPreferences, renderAPI) == 136);

struct SlVersion {
	uint32_t major = 0;
	uint32_t minor = 0;
	uint32_t build = 0;
};

struct SlAdapterInfo {
	SlBase         base {nullptr, kGuidAdapterInfo, 1};
	const uint8_t* deviceLUID       = nullptr;
	uint32_t       deviceLUIDSize   = 0;
	void*          vkPhysicalDevice = nullptr;
};
static_assert(offsetof(SlAdapterInfo, vkPhysicalDevice) == 48);

struct SlFeatureRequirements {
	SlBase          base {nullptr, kGuidFeatureReqs, 2};
	uint32_t        flags                          = 0;
	uint32_t        maxNumCPUThreads               = 0;
	uint32_t        maxNumViewports                = 0;
	uint32_t        numRequiredTags                = 0;
	const uint32_t* requiredTags                   = nullptr;
	SlVersion       osVersionDetected              = {};
	SlVersion       osVersionRequired              = {};
	SlVersion       driverVersionDetected          = {};
	SlVersion       driverVersionRequired          = {};
	uint32_t        vkNumComputeQueuesRequired     = 0;
	uint32_t        vkNumGraphicsQueuesRequired    = 0;
	uint32_t        vkNumDeviceExtensions          = 0;
	const char**    vkDeviceExtensions             = nullptr;
	uint32_t        vkNumInstanceExtensions        = 0;
	const char**    vkInstanceExtensions           = nullptr;
	uint32_t        vkNumFeatures12                = 0;
	const char**    vkFeatures12                   = nullptr;
	uint32_t        vkNumFeatures13                = 0;
	const char**    vkFeatures13                   = nullptr;
	uint32_t        vkNumOpticalFlowQueuesRequired = 0;
};
static_assert(offsetof(SlFeatureRequirements, vkNumOpticalFlowQueuesRequired) == 176);

struct SlResource {
	SlBase   base {nullptr, kGuidResource, 1};
	uint8_t  type              = kResTex2d;
	void*    native            = nullptr;
	void*    memory            = nullptr;
	void*    view              = nullptr;
	uint32_t state             = 0;
	uint32_t width             = 0;
	uint32_t height            = 0;
	uint32_t nativeFormat      = 0;
	uint32_t mipLevels         = 1;
	uint32_t arrayLayers       = 1;
	uint64_t gpuVirtualAddress = 0;
	uint32_t flags             = 0;
	uint32_t usage             = 0;
	uint16_t internalFlags     = 0;
	uint16_t reserved          = 0;
};
static_assert(sizeof(SlResource) == 112);

struct SlExtent {
	uint32_t top    = 0;
	uint32_t left   = 0;
	uint32_t width  = 0;
	uint32_t height = 0;
};

struct SlResourceTag {
	SlBase      base {nullptr, kGuidResourceTag, 1};
	SlResource* resource  = nullptr;
	uint32_t    type      = 0;
	uint32_t    lifecycle = kLifeValidPresent;
	SlExtent    extent    = {};
};
static_assert(sizeof(SlResourceTag) == 64);

struct SlConstants {
	SlBase  base {nullptr, kGuidConstants, 2};
	float   cameraViewToClip[16]     = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
	float   clipToCameraView[16]     = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
	float   clipToLensClip[16]       = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
	float   clipToPrevClip[16]       = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
	float   prevClipToClip[16]       = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
	float   jitterOffset[2]          = {0.0f, 0.0f};
	float   mvecScale[2]             = {1.0f, 1.0f};
	float   cameraPinholeOffset[2]   = {0.0f, 0.0f};
	float   cameraPos[3]             = {0.0f, 0.0f, 0.0f};
	float   cameraUp[3]              = {0.0f, 1.0f, 0.0f};
	float   cameraRight[3]           = {1.0f, 0.0f, 0.0f};
	float   cameraFwd[3]             = {0.0f, 0.0f, 1.0f};
	float   cameraNear               = 0.1f;
	float   cameraFar                = 10000.0f;
	float   cameraFOV                = 1.04719755f;
	float   cameraAspectRatio        = 16.0f / 9.0f;
	float   motionVectorsInvalidValue = FLT_MAX;
	uint8_t depthInverted            = kSlTrue;
	uint8_t cameraMotionIncluded     = kSlTrue;
	uint8_t motionVectors3D          = kSlFalse;
	uint8_t reset                    = kSlFalse;
	uint8_t orthographicProjection   = kSlFalse;
	uint8_t motionVectorsDilated     = kSlFalse;
	uint8_t motionVectorsJittered    = kSlFalse;
	float   minRelativeLinearDepthObjectSeparation = 40.0f;
};
static_assert(sizeof(SlConstants) == 456);

struct SlViewportHandle {
	SlBase   base {nullptr, kGuidViewport, 1};
	uint32_t value = 0;
};

struct SlDlssgOptions {
	SlBase   base {nullptr, kGuidDlssgOptions, 5};
	uint32_t mode                             = kDlssgOff;
	uint32_t numFramesToGenerate              = 1;
	uint32_t flags                            = 0;
	uint32_t dynamicResWidth                  = 0;
	uint32_t dynamicResHeight                 = 0;
	uint32_t numBackBuffers                   = 0;
	uint32_t mvecDepthWidth                   = 0;
	uint32_t mvecDepthHeight                  = 0;
	uint32_t colorWidth                       = 0;
	uint32_t colorHeight                      = 0;
	uint32_t colorBufferFormat                = 0;
	uint32_t mvecBufferFormat                 = 0;
	uint32_t depthBufferFormat                = 0;
	uint32_t hudLessBufferFormat              = 0;
	uint32_t uiBufferFormat                   = 0;
	void (*onErrorCallback)(const int32_t*)   = nullptr;
	uint8_t  reserved15                       = kSlInvalid;
	uint32_t queueParallelismMode             = 0;
	uint8_t  enableUserInterfaceRecomposition = kSlFalse;
	float    dynamicTargetFrameRate           = 0.0f;
};

struct SlDlssgState {
	SlBase   base {nullptr, kGuidDlssgState, 4};
	uint64_t estimatedVRAMUsageInBytes       = 0;
	uint32_t status                          = 0;
	uint32_t minWidthOrHeight                = 0;
	uint32_t numFramesActuallyPresented      = 0;
	uint32_t numFramesToGenerateMax          = 0;
	uint8_t  reserved4                       = 0;
	uint8_t  isVsyncSupportAvailable         = 0;
	void*    inputsProcessingCompletionFence = nullptr;
	uint64_t lastPresentInputsFenceValue     = 0;
	uint8_t  isDynamicMfgSupported           = 0;
};

struct SlReflexOptions {
	SlBase   base {nullptr, kGuidReflexOptions, 1};
	uint32_t mode                 = kReflexLowLatencyBoost;
	uint32_t frameLimitUs         = 0;
	bool     useMarkersToOptimize = false;
	uint16_t virtualKey           = 0;
	uint32_t idThread             = 0;
};

struct SlDlssOptions {
	SlBase   base {nullptr, kGuidDlssOptions, 3};
	uint32_t mode                   = kDlssModeOff;
	uint32_t outputWidth            = 0xFFFFFFFFu;
	uint32_t outputHeight           = 0xFFFFFFFFu;
	float    sharpness              = 0.0f;
	float    preExposure            = 1.0f;
	float    exposureScale          = 1.0f;
	uint8_t  colorBuffersHDR        = kSlTrue;
	uint8_t  indicatorInvertAxisX   = kSlFalse;
	uint8_t  indicatorInvertAxisY   = kSlFalse;
	uint32_t dlaaPreset             = 0u;
	uint32_t qualityPreset          = 0u;
	uint32_t balancedPreset         = 0u;
	uint32_t performancePreset      = 0u;
	uint32_t ultraPerformancePreset = 0u;
	uint32_t ultraQualityPreset     = 0u;
	uint8_t  useAutoExposure        = kSlFalse;
	uint8_t  alphaUpscalingEnabled  = kSlFalse;
};
static_assert(offsetof(SlDlssOptions, colorBuffersHDR) == 56);
static_assert(offsetof(SlDlssOptions, dlaaPreset) == 60);
static_assert(offsetof(SlDlssOptions, useAutoExposure) == 84);
static_assert(sizeof(SlDlssOptions) == 88);

// Pure FSR3 constant bundle passed into Streamline constants builder.
// NOTE: mvec_scale MUST be raw UV-space scale from cbFSR3Upscaler (NOT multiplied by renderW/H).
struct Fsr3Constants {
	uint32_t render_w                = 0;
	uint32_t render_h                = 0;
	uint32_t upscale_w               = 0;
	uint32_t upscale_h               = 0;
	float    device_to_view_depth[4] = {};
	float    jitter[2]               = {};
	float    mvec_scale[2]           = {};
	float    mvec_jitter_cancel[2]   = {};
	float    tan_half_fov            = 0.0f;
	float    frame_index             = 0.0f;
	float    delta_time              = 0.0f;
	bool     valid                   = false;
};

[[nodiscard]] inline SlConstants BuildSlConstants(const Fsr3Constants& cb, uint32_t fallback_w,
                                                  uint32_t fallback_h, bool reset) noexcept {
	SlConstants consts {};
	if (fallback_h > 0u) {
		consts.cameraAspectRatio = static_cast<float>(fallback_w) / static_cast<float>(fallback_h);
	}
	if (cb.valid) {
		// Streamline expects raw UV-space motion vector scale and render-space jitter directly.
		consts.jitterOffset[0] = cb.jitter[0];
		consts.jitterOffset[1] = cb.jitter[1];
		consts.mvecScale[0]    = cb.mvec_scale[0];
		consts.mvecScale[1]    = cb.mvec_scale[1];
		if (cb.tan_half_fov > 0.05f && cb.tan_half_fov < 5.0f) {
			consts.cameraFOV = 2.0f * std::atan(cb.tan_half_fov);
		}
		if (cb.upscale_h > 0u) {
			consts.cameraAspectRatio = static_cast<float>(cb.upscale_w) / static_cast<float>(cb.upscale_h);
		}
		const bool inv_z = (cb.device_to_view_depth[0] <= 0.0f || cb.device_to_view_depth[2] < 0.0f);
		consts.depthInverted = inv_z ? kSlTrue : kSlFalse;
		consts.motionVectorsJittered =
		    (std::fabs(cb.mvec_jitter_cancel[0]) > 1e-6f || std::fabs(cb.mvec_jitter_cancel[1]) > 1e-6f)
		        ? kSlTrue
		        : kSlFalse;
		const float d0 = cb.device_to_view_depth[0];
		const float d1 = cb.device_to_view_depth[1];
		const float d2 = cb.device_to_view_depth[2];
		if (std::fabs(d2) > 1e-6f) {
			const float z1 = std::fabs(d0 + d1) > 1e-7f ? std::fabs(d2 / (d0 + d1)) : 0.1f;
			const float z0 = std::fabs(d1) > 1e-7f ? std::fabs(d2 / d1) : 10000.0f;
			consts.cameraNear = std::clamp(inv_z ? z1 : z0, 0.01f, 1000.0f);
			consts.cameraFar  = std::clamp(inv_z ? z0 : z1, consts.cameraNear + 1.0f, 100000.0f);
		}
	}
	consts.reset = reset ? kSlTrue : kSlFalse;
	return consts;
}

[[nodiscard]] inline std::string ToLowerAscii(std::string_view sv) {
	std::string out;
	out.reserve(sv.size());
	for (char c: sv) {
		if (c >= 'A' && c <= 'Z') {
			out.push_back(static_cast<char>(c - 'A' + 'a'));
		} else {
			out.push_back(c);
		}
	}
	return out;
}

[[nodiscard]] inline bool ParseBoolFlag(const char* v) noexcept {
	return v != nullptr && (v[0] == '1' || v[0] == 't' || v[0] == 'T' || v[0] == 'y' || v[0] == 'Y');
}

// Parses KYTY_DLSS_FG_MULT: clamped to [2, 4], default 2.
[[nodiscard]] inline uint32_t ParseFgMultiplier(const char* v) noexcept {
	if (v == nullptr || v[0] == '\0') return 2u;
	char* end = nullptr;
	const unsigned long parsed = std::strtoul(v, &end, 10);
	if (end == v || (end != nullptr && *end != '\0')) return 2u;
	if (parsed < 2ul) return 2u;
	if (parsed > 4ul) return 4u;
	return static_cast<uint32_t>(parsed);
}

// Parses KYTY_NVIDIA_REFLEX: "off"|"0" -> 0, "on"|"1" -> 1, "boost"|"2" -> 2.
// When default_boost_if_unset is true (e.g. inside Streamline FG), empty/null returns kReflexLowLatencyBoost.
[[nodiscard]] inline uint32_t ParseReflexMode(const char* v, bool default_boost_if_unset = false) noexcept {
	if (v == nullptr || v[0] == '\0') {
		return default_boost_if_unset ? kReflexLowLatencyBoost : kReflexOff;
	}
	const std::string m = ToLowerAscii(v);
	if (m == "boost" || m == "2" || m == "on+boost" || m == "on_boost") return kReflexLowLatencyBoost;
	if (m == "on" || m == "1" || m == "true") return kReflexLowLatency;
	if (m == "off" || m == "0" || m == "false") return kReflexOff;
	return default_boost_if_unset ? kReflexLowLatencyBoost : kReflexOff;
}

// Parses KYTY_DLSS_SR_MODE (or fallback KYTY_DLSS_QUALITY).
// Returns kDlssModeOff if "auto" is passed to indicate dynamic ratio matching when requested.
[[nodiscard]] inline uint32_t ParseSrMode(const char* sr_mode_env, const char* quality_env = nullptr) noexcept {
	const char* v = (sr_mode_env != nullptr && sr_mode_env[0] != '\0') ? sr_mode_env : quality_env;
	if (v == nullptr || v[0] == '\0') return kDlssModeMaxQuality;
	const std::string m = ToLowerAscii(v);
	if (m == "auto") return kDlssModeMaxQuality;
	if (m == "dlaa" || m == "native") return kDlssModeDLAA;
	if (m == "balanced") return kDlssModeBalanced;
	if (m == "performance" || m == "perf") return kDlssModeMaxPerformance;
	if (m == "ultra_performance" || m == "ultraperf") return kDlssModeUltraPerformance;
	return kDlssModeMaxQuality;
}

// Matches effective DLSS SR mode to actual DRS render/upscale ratio.
[[nodiscard]] inline uint32_t MatchSrModeForRatio(uint32_t ren_w, uint32_t ren_h,
                                                  uint32_t out_w, uint32_t out_h) noexcept {
	if (ren_w == 0u || ren_h == 0u || out_w == 0u || out_h == 0u) return kDlssModeMaxQuality;
	if (ren_w == out_w && ren_h == out_h) return kDlssModeDLAA;
	const float scale = static_cast<float>(ren_w) / static_cast<float>(out_w);
	if (scale < 0.40f) return kDlssModeUltraPerformance;
	if (scale <= 0.54f) return kDlssModeMaxPerformance;
	if (scale <= 0.63f) return kDlssModeBalanced;
	return kDlssModeMaxQuality;
}

// Parses KYTY_DLSS_SR_PRESET: default Preset E (5, fast CNN). Supports K(11), M(13), J(10), L(12), E(5), default(0).
[[nodiscard]] inline uint32_t ParseSrPreset(const char* v) noexcept {
	if (v == nullptr || v[0] == '\0') return 5u;
	const std::string m = ToLowerAscii(v);
	if (m == "default" || m == "0") return 0u;
	if (m == "k" || m == "11") return 11u;
	if (m == "m" || m == "13") return 13u;
	if (m == "j" || m == "10") return 10u;
	if (m == "l" || m == "12") return 12u;
	if (m == "e" || m == "5") return 5u;
	return 5u;
}

[[nodiscard]] inline const char* SrModeToString(uint32_t m) noexcept {
	switch (m) {
		case kDlssModeMaxPerformance: return "Performance";
		case kDlssModeBalanced: return "Balanced";
		case kDlssModeMaxQuality: return "Quality";
		case kDlssModeUltraPerformance: return "UltraPerf";
		case kDlssModeDLAA: return "DLAA";
		default: return "Off";
	}
}

[[nodiscard]] inline const char* ReflexModeToString(uint32_t m) noexcept {
	switch (m) {
		case kReflexLowLatency: return "On";
		case kReflexLowLatencyBoost: return "Boost";
		default: return "Off";
	}
}

// Inspection result for a user-supplied Streamline SDK directory.
struct StreamlineDirStatus {
	std::filesystem::path    resolved_bin_dir;
	bool                     dir_exists = false;
	bool                     fg_ready   = false;
	bool                     sr_ready   = false;
	std::vector<std::string> missing_fg;
	std::vector<std::string> missing_sr;
};

[[nodiscard]] inline bool FileExistsInDir(const std::filesystem::path& dir, const char* filename) {
	std::error_code ec;
	return std::filesystem::is_regular_file(dir / filename, ec);
}

// Accepts either:
//   1) direct DLL directory (<dir>/sl.interposer.dll), or
//   2) unpacked SDK root (<dir>/bin/x64/sl.interposer.dll).
[[nodiscard]] inline StreamlineDirStatus InspectStreamlineDir(const std::filesystem::path& input_dir) {
	StreamlineDirStatus st {};
	if (input_dir.empty()) {
		for (const char* name: kRequiredFgDlls) st.missing_fg.emplace_back(name);
		for (const char* name: kOptionalSrDlls) st.missing_sr.emplace_back(name);
		return st;
	}

	std::error_code ec;
	if (!std::filesystem::is_directory(input_dir, ec)) {
		st.resolved_bin_dir = input_dir;
		for (const char* name: kRequiredFgDlls) st.missing_fg.emplace_back(name);
		for (const char* name: kOptionalSrDlls) st.missing_sr.emplace_back(name);
		return st;
	}

	st.dir_exists = true;
	const auto nested = input_dir / "bin" / "x64";
	if (FileExistsInDir(input_dir, "sl.interposer.dll")) {
		st.resolved_bin_dir = input_dir;
	} else if (std::filesystem::is_directory(nested, ec)) {
		st.resolved_bin_dir = nested;
	} else {
		st.resolved_bin_dir = input_dir;
	}

	for (const char* name: kRequiredFgDlls) {
		if (!FileExistsInDir(st.resolved_bin_dir, name)) {
			st.missing_fg.emplace_back(name);
		}
	}
	for (const char* name: kOptionalSrDlls) {
		if (!FileExistsInDir(st.resolved_bin_dir, name)) {
			st.missing_sr.emplace_back(name);
		}
	}
	st.fg_ready = st.missing_fg.empty();
	st.sr_ready = st.fg_ready && st.missing_sr.empty();
	return st;
}

// Formalized mode routing contract (Decision 2-A):
// - When DLSS FG is requested AND Streamline dir has all 6 required DLLs:
//     * use_streamline = true, use_ngx_bridge = false (strict mutual exclusion)
//     * native_reflex_mode = 0 (Streamline Reflex owns latency control)
//     * use_streamline_sr = want_sr && sl_sr_ready (otherwise falls back cleanly to game FSR3)
// - Otherwise (FG off OR dir missing/incomplete):
//     * use_streamline = false, use_streamline_sr = false
//     * use_ngx_bridge = want_sr (preserves existing GPL-clean _nvngx.dll bridge)
//     * native_reflex_mode = requested_reflex_mode (VK_NV_low_latency2 without external DLLs)
struct ModeRoutingPlan {
	bool     use_streamline         = false;
	bool     use_streamline_fg      = false;
	bool     use_streamline_sr      = false;
	bool     use_ngx_bridge         = false;
	uint32_t streamline_reflex_mode = kReflexOff;
	uint32_t native_reflex_mode     = kReflexOff;
	bool     sr_fallback_to_fsr3    = false;
};

[[nodiscard]] inline ModeRoutingPlan ResolveModeRouting(bool want_fg, bool sl_fg_ready,
                                                        bool want_sr, bool sl_sr_ready,
                                                        uint32_t requested_reflex_mode) noexcept {
	ModeRoutingPlan plan {};
	if (want_fg && sl_fg_ready) {
		plan.use_streamline         = true;
		plan.use_streamline_fg      = true;
		plan.use_streamline_sr      = want_sr && sl_sr_ready;
		plan.use_ngx_bridge         = false;
		plan.sr_fallback_to_fsr3    = want_sr && !sl_sr_ready;
		plan.native_reflex_mode     = kReflexOff;
		plan.streamline_reflex_mode = (requested_reflex_mode != kReflexOff)
		                                  ? requested_reflex_mode
		                                  : kReflexLowLatencyBoost;
	} else {
		plan.use_streamline         = false;
		plan.use_streamline_fg      = false;
		plan.use_streamline_sr      = false;
		plan.use_ngx_bridge         = want_sr;
		plan.sr_fallback_to_fsr3    = false;
		plan.streamline_reflex_mode = kReflexOff;
		plan.native_reflex_mode     = requested_reflex_mode;
	}
	return plan;
}

} // namespace Libs::Graphics::StreamlineDlss::Core
