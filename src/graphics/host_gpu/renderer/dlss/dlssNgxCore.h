// SPDX-License-Identifier: GPL-2.0-only
// Modified 2026-12-20: M20 set verified default DLSS MV signs (-1, -1) (GPL-2.0-only).
// Platform-independent DLSS SR Bridge core: environment config, INgxBackend interface,
// feature handle lifecycle (DRS + deferred release + InReset), and 2-stage FSR3 dispatch state machine.

#pragma once

#include "dlssFsr3Parser.h"
#include "dlssNgxAbi.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace Libs::Graphics::Dlss {

constexpr uint32_t kNvidiaVendorId = 0x10DEu;

[[nodiscard]] inline bool IsNvidiaVendor(uint32_t vendorId) noexcept {
	return vendorId == kNvidiaVendorId;
}

enum class QualityOverride : uint32_t {
	Auto = 0,
	Quality,
	Balanced,
	Performance,
	UltraPerformance,
	DLAA,
};

struct DlssConfig {
	bool            enableSr      = false; // KYTY_DLSS_SR=0|1 (default 0)
	bool            probeOnly     = false; // KYTY_DLSS_PROBE=0|1 (default 0)
	QualityOverride quality       = QualityOverride::Auto;
	float           sharpness     = 0.0f;  // KYTY_DLSS_SHARPNESS=<float>
	DlssSignConfig  signs {};              // KYTY_DLSS_MV_SIGN_X/Y, KYTY_DLSS_JITTER_SIGN_X/Y
	std::string     coreDllPath;           // KYTY_DLSS_CORE_DLL=<path>
	std::string     dlssDllDir;            // KYTY_DLSS_DLL_DIR=<utf-8 directory containing nvngx_dlss.dll>

	[[nodiscard]] bool WantsNgx() const noexcept {
		return enableSr || probeOnly;
	}
};

using DlssRuntimeConfig = DlssConfig;

// UTF-8 -> UTF-16 conversion helper (GPL-2.0 clean, uses MultiByteToWideChar on Windows).
inline std::wstring Utf8ToWidePath(const std::string& utf8) {
	if (utf8.empty()) return {};
#if defined(_WIN32)
	const int needed = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), nullptr, 0);
	if (needed <= 0) return {};
	std::wstring out(static_cast<size_t>(needed), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), out.data(), needed);
	return out;
#else
	std::wstring out;
	out.reserve(utf8.size());
	for (unsigned char c : utf8) {
		out.push_back(static_cast<wchar_t>(c));
	}
	return out;
#endif
}

// Builds ordered search directories for nvngx_dlss.dll: user KYTY_DLSS_DLL_DIR (when present and existing)
// is placed FIRST before exeDir, appDataDir, and coreDllDir.
inline std::vector<std::wstring> BuildDlssSearchDirs(const std::string& customDirUtf8,
                                                     const std::wstring& exeDir,
                                                     const std::wstring& appDataDir,
                                                     const std::wstring& coreDllDir,
                                                     bool checkExists = true) {
	std::vector<std::wstring> dirs;
	const auto pushUnique = [&dirs](const std::wstring& dir) {
		if (dir.empty()) return;
		if (std::find(dirs.begin(), dirs.end(), dir) == dirs.end()) {
			dirs.push_back(dir);
		}
	};
	if (!customDirUtf8.empty()) {
		const std::wstring customWide = Utf8ToWidePath(customDirUtf8);
		if (!customWide.empty()) {
			bool ok = true;
			if (checkExists) {
				std::error_code ec;
#if defined(_WIN32)
				ok = std::filesystem::exists(std::filesystem::path(customWide), ec);
#else
				ok = std::filesystem::exists(std::filesystem::path(customDirUtf8), ec);
#endif
			}
			if (ok) {
				pushUnique(customWide);
			}
		}
	}
	pushUnique(exeDir);
	pushUnique(appDataDir);
	pushUnique(coreDllDir);
	return dirs;
}

inline bool ParseEnvBool(const char* value, bool defaultValue = false) noexcept {
	if (value == nullptr || value[0] == '\0') return defaultValue;
	if (value[0] == '1' || value[0] == 'y' || value[0] == 'Y' || value[0] == 't' || value[0] == 'T') {
		return true;
	}
	if (value[0] == '0' || value[0] == 'n' || value[0] == 'N' || value[0] == 'f' || value[0] == 'F') {
		return false;
	}
	return defaultValue;
}

inline float ParseEnvSign(const char* value, float defaultValue = 1.0f) noexcept {
	if (value == nullptr || value[0] == '\0') return defaultValue;
	char* end = nullptr;
	const float parsed = std::strtof(value, &end);
	if (end == value || !std::isfinite(parsed) || std::fabs(parsed) < 1e-6f) {
		return defaultValue;
	}
	return parsed < 0.0f ? -1.0f : 1.0f;
}

inline float ParseEnvFloat(const char* value, float defaultValue, float minVal, float maxVal) noexcept {
	if (value == nullptr || value[0] == '\0') return defaultValue;
	char* end = nullptr;
	const float parsed = std::strtof(value, &end);
	if (end == value || !std::isfinite(parsed)) {
		return defaultValue;
	}
	return std::clamp(parsed, minVal, maxVal);
}

inline QualityOverride ParseQualityOverride(const char* value) noexcept {
	if (value == nullptr || value[0] == '\0') return QualityOverride::Auto;
	std::string s(value);
	for (char& ch : s) {
		ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
	}
	if (s == "quality") return QualityOverride::Quality;
	if (s == "balanced") return QualityOverride::Balanced;
	if (s == "performance") return QualityOverride::Performance;
	if (s == "ultra_performance" || s == "ultraperformance") return QualityOverride::UltraPerformance;
	if (s == "dlaa") return QualityOverride::DLAA;
	return QualityOverride::Auto;
}

inline const char* QualityName(DlssQualityPreset q) noexcept {
	switch (q) {
		case DlssQualityPreset::UltraPerformance: return "ultra_performance";
		case DlssQualityPreset::Performance:      return "performance";
		case DlssQualityPreset::Balanced:         return "balanced";
		case DlssQualityPreset::Quality:          return "quality";
		case DlssQualityPreset::DLAA:             return "dlaa";
	}
	return "quality";
}

inline Abi::NgxPerfQuality ToNgxPerfQuality(DlssQualityPreset q) noexcept {
	switch (q) {
		case DlssQualityPreset::UltraPerformance: return Abi::NgxPerfQuality::UltraPerformance;
		case DlssQualityPreset::Performance:      return Abi::NgxPerfQuality::MaxPerf;
		case DlssQualityPreset::Balanced:         return Abi::NgxPerfQuality::Balanced;
		case DlssQualityPreset::Quality:          return Abi::NgxPerfQuality::MaxQuality;
		case DlssQualityPreset::DLAA:             return Abi::NgxPerfQuality::DLAA;
	}
	return Abi::NgxPerfQuality::MaxQuality;
}

inline DlssQualityPreset ResolveQuality(QualityOverride ov, DlssQualityPreset autoPreset) noexcept {
	switch (ov) {
		case QualityOverride::Auto:             return autoPreset;
		case QualityOverride::Quality:          return DlssQualityPreset::Quality;
		case QualityOverride::Balanced:         return DlssQualityPreset::Balanced;
		case QualityOverride::Performance:      return DlssQualityPreset::Performance;
		case QualityOverride::UltraPerformance: return DlssQualityPreset::UltraPerformance;
		case QualityOverride::DLAA:             return DlssQualityPreset::DLAA;
	}
	return autoPreset;
}

using EnvGetter = std::function<const char*(const char*)>;

inline DlssConfig ReadDlssConfig(const EnvGetter& getEnv = [](const char* k) { return std::getenv(k); }) {
	DlssConfig cfg {};
	cfg.enableSr          = ParseEnvBool(getEnv("KYTY_DLSS_SR"), false);
	cfg.probeOnly         = ParseEnvBool(getEnv("KYTY_DLSS_PROBE"), false);
	cfg.quality           = ParseQualityOverride(getEnv("KYTY_DLSS_QUALITY"));
	cfg.sharpness         = ParseEnvFloat(getEnv("KYTY_DLSS_SHARPNESS"), 0.0f, 0.0f, 1.0f);
	cfg.signs.mvSignX     = ParseEnvSign(getEnv("KYTY_DLSS_MV_SIGN_X"), -1.0f);
	cfg.signs.mvSignY     = ParseEnvSign(getEnv("KYTY_DLSS_MV_SIGN_Y"), -1.0f);
	cfg.signs.jitterSignX = ParseEnvSign(getEnv("KYTY_DLSS_JITTER_SIGN_X"), 1.0f);
	cfg.signs.jitterSignY = ParseEnvSign(getEnv("KYTY_DLSS_JITTER_SIGN_Y"), 1.0f);
	if (const char* dll = getEnv("KYTY_DLSS_CORE_DLL"); dll != nullptr && dll[0] != '\0') {
		cfg.coreDllPath = dll;
	}
	if (const char* dllDir = getEnv("KYTY_DLSS_DLL_DIR"); dllDir != nullptr && dllDir[0] != '\0') {
		cfg.dlssDllDir = dllDir;
	}
	return cfg;
}

struct DlssFeatureKey {
	uint32_t          maxRenderWidth  = 0;
	uint32_t          maxRenderHeight = 0;
	uint32_t          upscaleWidth    = 0;
	uint32_t          upscaleHeight   = 0;
	DlssQualityPreset quality         = DlssQualityPreset::Quality;
	int32_t           featureFlags    = 0;

	[[nodiscard]] bool operator==(const DlssFeatureKey& rhs) const noexcept {
		return maxRenderWidth == rhs.maxRenderWidth &&
		       maxRenderHeight == rhs.maxRenderHeight &&
		       upscaleWidth == rhs.upscaleWidth &&
		       upscaleHeight == rhs.upscaleHeight &&
		       quality == rhs.quality &&
		       featureFlags == rhs.featureFlags;
	}
};

struct DlssResourceBinding {
	VkImage                 image            = {};
	VkImageView             imageView        = {};
	VkFormat                format           = {};
	uint32_t                width            = 0;
	uint32_t                height           = 0;
	VkImageSubresourceRange subresourceRange = {};
	bool                    readWrite        = false;
};

struct DlssEvaluateRequest {
	VkCommandBuffer     cmdBuffer = {};
	DlssEvalParams      params {};
	DlssQualityPreset   quality   = DlssQualityPreset::Quality;
	float               sharpness = 0.0f;
	DlssResourceBinding color {};
	DlssResourceBinding depth {};
	DlssResourceBinding motionVectors {};
	DlssResourceBinding output {};
};

// Abstract backend interface for dependency injection (real Win32 _nvngx.dll loader vs unit-test mock).
class INgxBackend {
public:
	virtual ~INgxBackend() = default;

	virtual void                     SetDlssDllDir(const std::string& /*dlssDllDirUtf8*/) {}
	virtual bool                     LoadCore(const std::string& explicitCoreDllPath, std::string& outStatus) = 0;
	virtual std::vector<std::string> GetRequiredInstanceExtensions()                                          = 0;
	virtual std::vector<std::string> GetRequiredDeviceExtensions(VkInstance instance, VkPhysicalDevice phys)  = 0;
	virtual bool                     Initialize(VkInstance instance, VkPhysicalDevice phys, VkDevice device,
	                                            std::string& outStatus)                                       = 0;
	virtual void                     Shutdown(VkDevice device)                                                = 0;
	[[nodiscard]] virtual bool       IsAvailable() const noexcept                                             = 0;
	[[nodiscard]] virtual std::string CoreDllPath() const                                                     = 0;

	virtual Abi::NgxHandle* CreateDlssFeature(VkCommandBuffer cmdBuf, const DlssFeatureKey& key)              = 0;
	virtual bool            ReleaseDlssFeature(Abi::NgxHandle* handle)                                        = 0;
	virtual bool            EvaluateDlssFeature(Abi::NgxHandle* handle, const DlssEvaluateRequest& req)       = 0;
};

using DeferredTaskScheduler = std::function<void(std::function<void()>)>;
using LogCallback           = std::function<void(const std::string&)>;

// Manages NGX handle lifecycle: DRS without recreation, deferred release on upscale/quality change, forced InReset=1.
class DlssSessionManager {
public:
	DlssSessionManager() = default;

	void Configure(const DlssConfig& config, std::shared_ptr<INgxBackend> backend,
	               DeferredTaskScheduler deferFn = {}, LogCallback logFn = {}) {
		m_config  = config;
		m_backend = std::move(backend);
		m_defer   = std::move(deferFn);
		m_log     = std::move(logFn);
	}

	void SetDeferredScheduler(DeferredTaskScheduler deferFn) {
		m_defer = std::move(deferFn);
	}

	[[nodiscard]] const DlssConfig& Config() const noexcept { return m_config; }
	[[nodiscard]] bool              IsReady() const noexcept {
		return m_initialized && m_backend != nullptr && m_backend->IsAvailable();
	}
	[[nodiscard]] bool              IsFeatureConfirmed() const noexcept {
		return m_featureConfirmed.load(std::memory_order_acquire);
	}
	[[nodiscard]] Abi::NgxHandle*   ActiveHandle() const noexcept { return m_activeHandle; }
	[[nodiscard]] uint64_t          HandleCreateCount() const noexcept { return m_handleCreateCount; }
	[[nodiscard]] uint64_t          HandleReleaseCount() const noexcept { return m_handleReleaseCount; }
	[[nodiscard]] uint64_t          EvaluateCount() const noexcept { return m_evaluateCount; }

	bool Initialize(VkInstance instance, VkPhysicalDevice phys, VkDevice device) {
		if (!m_config.WantsNgx() || m_backend == nullptr) {
			return false;
		}
		if (!m_config.dlssDllDir.empty()) {
			m_backend->SetDlssDllDir(m_config.dlssDllDir);
		}
		std::string loadStatus;
		if (!m_backend->LoadCore(m_config.coreDllPath, loadStatus)) {
			LogOnce("DLSS_NGX status=load_failed detail=" + loadStatus + " available=0");
			return false;
		}
		std::string initStatus;
		if (!m_backend->Initialize(instance, phys, device, initStatus)) {
			LogOnce("DLSS_NGX status=init_failed core_dll=" + m_backend->CoreDllPath() +
			        " detail=" + initStatus + " available=0");
			return false;
		}
		m_initialized = true;
		LogOnce("DLSS_NGX status=ok core_dll=" + m_backend->CoreDllPath() +
		        " detail=" + initStatus + " available=" + (m_backend->IsAvailable() ? "1" : "0"));
		return m_backend->IsAvailable();
	}

	void Shutdown(VkDevice device) {
		if (m_evaluateCount > 0u) {
			char buf[160];
			std::snprintf(buf, sizeof(buf), "DLSS_EVAL summary count=%llu creates=%llu releases=%llu",
			              static_cast<unsigned long long>(m_evaluateCount),
			              static_cast<unsigned long long>(m_handleCreateCount),
			              static_cast<unsigned long long>(m_handleReleaseCount));
			LogLine(buf);
		}
		if (m_activeHandle != nullptr && m_backend != nullptr) {
			m_backend->ReleaseDlssFeature(m_activeHandle);
			m_activeHandle = nullptr;
			++m_handleReleaseCount;
		}
		m_hasActiveKey = false;
		m_featureConfirmed.store(false, std::memory_order_release);
		if (m_initialized && m_backend != nullptr) {
			m_backend->Shutdown(device);
		}
		m_initialized = false;
	}

	static int32_t BuildFeatureFlags(const DlssEvalParams& p, float sharpness) noexcept {
		int32_t flags = Abi::kFlagAutoExposure;
		if (p.isHdr) flags |= Abi::kFlagIsHDR;
		if (p.mvLowRes) flags |= Abi::kFlagMVLowRes;
		if (p.mvJittered) flags |= Abi::kFlagMVJittered;
		if (p.depthInverted) flags |= Abi::kFlagDepthInverted;
		if (sharpness > 0.0f) flags |= Abi::kFlagDoSharpening;
		return flags;
	}

	bool Evaluate(DlssEvaluateRequest req) {
		if (!IsReady()) {
			return false;
		}
		req.quality   = ResolveQuality(m_config.quality, req.params.autoQuality);
		// ZM-C02: NGX rejects DLAA when DRS renders below output resolution; downgrade safely to Quality.
		if (req.quality == DlssQualityPreset::DLAA &&
		    (req.params.renderWidth != req.params.upscaleWidth ||
		     req.params.renderHeight != req.params.upscaleHeight)) {
			req.quality = DlssQualityPreset::Quality;
		}
		req.sharpness = m_config.sharpness;

		// Direct1440V2 can keep maxRender=3840x2160 while upscale=2560x1440; NGX rejects max > out (0xbad00005).
		const uint32_t clampedMaxW = std::min(req.params.maxRenderWidth, req.params.upscaleWidth);
		const uint32_t clampedMaxH = std::min(req.params.maxRenderHeight, req.params.upscaleHeight);
		const uint32_t maxRenderW  = std::max(clampedMaxW, req.params.renderWidth);
		const uint32_t maxRenderH  = std::max(clampedMaxH, req.params.renderHeight);
		const DlssFeatureKey desiredKey {
		    .maxRenderWidth  = maxRenderW,
		    .maxRenderHeight = maxRenderH,
		    .upscaleWidth    = req.params.upscaleWidth,
		    .upscaleHeight   = req.params.upscaleHeight,
		    .quality         = req.quality,
		    .featureFlags    = BuildFeatureFlags(req.params, req.sharpness),
		};

		// DRS invariant: renderWidth/renderHeight changes within [maxRenderW, maxRenderH] do NOT recreate the handle.
		// Only upscaleSize, maxRenderSize growth, quality, or featureFlags trigger recreation.
		const bool needRecreate =
		    (m_activeHandle == nullptr) || !m_hasActiveKey ||
		    m_activeKey.upscaleWidth != desiredKey.upscaleWidth ||
		    m_activeKey.upscaleHeight != desiredKey.upscaleHeight ||
		    m_activeKey.quality != desiredKey.quality ||
		    m_activeKey.featureFlags != desiredKey.featureFlags ||
		    desiredKey.maxRenderWidth > m_activeKey.maxRenderWidth ||
		    desiredKey.maxRenderHeight > m_activeKey.maxRenderHeight;

		if (needRecreate) {
			if (m_activeHandle != nullptr) {
				Abi::NgxHandle* oldHandle = m_activeHandle;
				m_activeHandle            = nullptr;
				auto backendRef           = m_backend;
				auto releaseFn            = [backendRef, oldHandle]() {
					if (backendRef != nullptr) {
						backendRef->ReleaseDlssFeature(oldHandle);
					}
				};
				if (m_defer) {
					m_defer(std::move(releaseFn));
				} else {
					releaseFn();
				}
				++m_handleReleaseCount;
			}

			m_activeHandle = m_backend->CreateDlssFeature(req.cmdBuffer, desiredKey);
			if (m_activeHandle == nullptr) {
				m_hasActiveKey = false;
				m_featureConfirmed.store(false, std::memory_order_release);
				return false;
			}
			m_activeKey    = desiredKey;
			m_hasActiveKey = true;
			++m_handleCreateCount;
			// Force history reset on the first frame of a newly created handle.
			req.params.reset = true;
			req.params.resetReasons |= ResetHandleRecreated;
		}

		const bool ok = m_backend->EvaluateDlssFeature(m_activeHandle, req);
		if (ok) {
			++m_evaluateCount;
			m_featureConfirmed.store(true, std::memory_order_release);
			if (m_evaluateCount == 1u) {
				char buf[192];
				std::snprintf(buf, sizeof(buf),
				              "DLSS_EVAL first_ok render=%ux%u upscale=%ux%u quality=%s reset=%u",
				              req.params.renderWidth, req.params.renderHeight,
				              req.params.upscaleWidth, req.params.upscaleHeight,
				              QualityName(req.quality), req.params.reset ? 1u : 0u);
				LogLine(buf);
			}
		} else {
			m_featureConfirmed.store(false, std::memory_order_release);
		}
		return ok;
	}

private:
	void LogLine(const std::string& line) {
		if (m_log) {
			m_log(line);
		} else {
			std::fprintf(stderr, "%s\n", line.c_str());
		}
	}

	void LogOnce(const std::string& line) {
		if (m_loggedStart) return;
		m_loggedStart = true;
		LogLine(line);
	}

	DlssConfig                   m_config {};
	std::shared_ptr<INgxBackend> m_backend;
	DeferredTaskScheduler        m_defer;
	LogCallback                  m_log;
	bool                         m_initialized        = false;
	bool                         m_loggedStart        = false;
	Abi::NgxHandle*              m_activeHandle       = nullptr;
	DlssFeatureKey               m_activeKey {};
	bool                         m_hasActiveKey       = false;
	std::atomic<bool>            m_featureConfirmed {false};
	uint64_t                     m_handleCreateCount  = 0;
	uint64_t                     m_handleReleaseCount = 0;
	uint64_t                     m_evaluateCount      = 0;
};

enum class DispatchAction : uint32_t {
	PassThrough = 0, // Run stock FSR3 dispatch
	Skip,            // Skip FSR3 pass (only PREPARE-INPUTS / PREPARE-REACTIVITY / LUMA-INSTABILITY)
	EvaluateDlss,    // Replace FSR3-ACCUMULATE with DLSS Evaluate
};

// Two-stage FSR3 -> DLSS interception state machine (strictly isolated from Bloom prepass and generic clear).
class DlssDispatchStateMachine {
public:
	void Reset() noexcept {
		m_frameActive   = false;
		m_lastParsed    = {};
		m_tracker.ResetState();
		m_probeFrames   = 0;
		m_lastProbeRW   = 0;
		m_lastProbeRH   = 0;
		m_lastProbeUW   = 0;
		m_lastProbeUH   = 0;
		m_probeLogCount = 0;
	}

	void CancelFrame() noexcept { m_frameActive = false; }

	[[nodiscard]] bool                  IsFrameActive() const noexcept { return m_frameActive; }
	[[nodiscard]] const DlssEvalParams& CapturedParams() const noexcept { return m_lastParsed.dlss; }
	[[nodiscard]] uint64_t              ProbeLogCount() const noexcept { return m_probeLogCount; }

	[[nodiscard]] bool ShouldSkipBeforeBindings(uint64_t shaderHash, const DlssConfig& config,
	                                            bool featureConfirmed = false) const noexcept {
		if (shaderHash != kHashFsr3PrepareReactivity && shaderHash != kHashFsr3LumaInstability) {
			return false;
		}
		return !config.probeOnly && config.enableSr && m_frameActive && featureConfirmed;
	}

	// Step A/B/C decision for a compute dispatch.
	// For PREPARE-INPUTS (0x5e221bbbc179b208), caller provides the 0x90 constant buffer slice (empty if unavailable).
	// Intermediate FSR3 passes (PREPARE-INPUTS / PREPARE-REACTIVITY / LUMA-INSTABILITY) are NEVER skipped until
	// featureConfirmed == true, ensuring a safe stock FSR3 fallback frame if CreateFeature/Evaluate fails.
	DispatchAction OnDispatch(uint64_t shaderHash, const DlssConfig& config, bool ngxReady,
	                          std::span<const uint8_t> cbBytes = {},
	                          const LogCallback& logFn = {}, bool featureConfirmed = false) {
		// Hard safety rule: NEVER skip Postprocessing>FSR3 (Bloom reads rw[0]) or generic clear.
		if (shaderHash == kHashFsr3PrepassMask || shaderHash == kHashGenericClear) {
			return DispatchAction::PassThrough;
		}

		if (!config.WantsNgx()) {
			m_frameActive = false;
			return DispatchAction::PassThrough;
		}

		if (shaderHash == kHashFsr3PrepareInputs) {
			// Auto-reset any stale capture from a dropped frame that never reached ACCUMULATE.
			m_frameActive = false;

			const ParseResult res = m_tracker.Update(cbBytes, config.signs);
			if (!res.ok) {
				return DispatchAction::PassThrough;
			}
			m_lastParsed = res;

			if (config.probeOnly) {
				MaybeLogProbe(res.dlss, logFn);
				return DispatchAction::PassThrough;
			}

			if (config.enableSr && ngxReady) {
				m_frameActive = true;
				return featureConfirmed ? DispatchAction::Skip : DispatchAction::PassThrough;
			}
			return DispatchAction::PassThrough;
		}

		if (shaderHash == kHashFsr3PrepareReactivity || shaderHash == kHashFsr3LumaInstability) {
			if (!config.probeOnly && config.enableSr && m_frameActive && featureConfirmed) {
				return DispatchAction::Skip;
			}
			return DispatchAction::PassThrough;
		}

		if (shaderHash == kHashFsr3Accumulate) {
			if (!config.probeOnly && config.enableSr && ngxReady && m_frameActive) {
				m_frameActive = false;
				return DispatchAction::EvaluateDlss;
			}
			m_frameActive = false;
			return DispatchAction::PassThrough;
		}

		return DispatchAction::PassThrough;
	}

private:
	void MaybeLogProbe(const DlssEvalParams& p, const LogCallback& logFn) {
		const bool dimChanged = (p.renderWidth != m_lastProbeRW) || (p.renderHeight != m_lastProbeRH) ||
		                        (p.upscaleWidth != m_lastProbeUW) || (p.upscaleHeight != m_lastProbeUH);
		const bool shouldLog  = (m_probeFrames % 120u == 0u) || dimChanged || p.reset;
		++m_probeFrames;
		if (!shouldLog) return;

		m_lastProbeRW = p.renderWidth;
		m_lastProbeRH = p.renderHeight;
		m_lastProbeUW = p.upscaleWidth;
		m_lastProbeUH = p.upscaleHeight;
		++m_probeLogCount;

		char buf[320];
		std::snprintf(buf, sizeof(buf),
		              "DLSS_PROBE frame=%llu render=%ux%u upscale=%ux%u jitter=(%.4f,%.4f) "
		              "mvScale=(%.1f,%.1f) fIdx=%.1f reset=%u(0x%x) autoQ=%s",
		              static_cast<unsigned long long>(m_probeFrames - 1u),
		              p.renderWidth, p.renderHeight, p.upscaleWidth, p.upscaleHeight,
		              p.jitterOffsetX, p.jitterOffsetY, p.mvecScaleX, p.mvecScaleY,
		              p.frameIndex, p.reset ? 1u : 0u, p.resetReasons, QualityName(p.autoQuality));
		if (logFn) {
			logFn(buf);
		} else {
			std::fprintf(stderr, "%s\n", buf);
		}
	}

	DlssFsr3Tracker m_tracker;
	ParseResult     m_lastParsed {};
	bool            m_frameActive   = false;
	uint64_t        m_probeFrames   = 0;
	uint32_t        m_lastProbeRW   = 0;
	uint32_t        m_lastProbeRH   = 0;
	uint32_t        m_lastProbeUW   = 0;
	uint32_t        m_lastProbeUH   = 0;
	uint64_t        m_probeLogCount = 0;
};

} // namespace Libs::Graphics::Dlss
