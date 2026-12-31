// SPDX-License-Identifier: GPL-2.0-only
// GPL-2.0 clean dynamic loader for NVIDIA NGX Vulkan (_nvngx.dll) and KyTy RenderExecutor bridge.
// Zero proprietary NVIDIA headers or static libraries are used or linked.

// Modified 2026-12-20: DLFAIL safe synchronous Evaluate + no premature MarkGpuModified on failure (GPL-2.0-only).
#include "graphics/host_gpu/renderer/dlss/dlssNgxBridge.h"

#if defined(KYTY_ENABLE_DLSS_NGX)

#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/renderer/cache/textureCache.h"
#include "graphics/host_gpu/renderer/commandRecorder.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/renderer/dlss/dlssNgxCore.h"
#include "graphics/presentation/streamlineDlss.h"
#include "graphics/host_gpu/renderer/image/image.h"
#include "graphics/host_gpu/renderer/pipeline/descriptors.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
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
namespace {

constexpr uint64_t kKytyNgxAppId   = 0x4B595459ull; // "KYTY"

bool HasExtensionName(const std::vector<vk::ExtensionProperties>& available, const char* name) noexcept {
	for (const auto& ext : available) {
		if (std::strcmp(ext.extensionName.data(), name) == 0) {
			return true;
		}
	}
	return false;
}

bool ContainsExtensionName(const std::vector<const char*>& list, const char* name) noexcept {
	for (const char* existing : list) {
		if (existing != nullptr && std::strcmp(existing, name) == 0) {
			return true;
		}
	}
	return false;
}

// Persistent storage for dynamically discovered Vulkan extension name strings.
std::mutex              g_extStorageMutex;
std::deque<std::string> g_extStorage;

const char* InternExtensionName(const std::string& name) {
	std::lock_guard lock(g_extStorageMutex);
	for (const auto& existing : g_extStorage) {
		if (existing == name) {
			return existing.c_str();
		}
	}
	g_extStorage.push_back(name);
	return g_extStorage.back().c_str();
}

#if defined(_WIN32)

std::string WideToUtf8(const std::wstring& w) {
	if (w.empty()) return {};
	const int needed = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
	                                       nullptr, 0, nullptr, nullptr);
	if (needed <= 0) return {};
	std::string out(static_cast<size_t>(needed), '\0');
	WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
	                    out.data(), needed, nullptr, nullptr);
	return out;
}

std::wstring Utf8ToWide(const std::string& s) {
	if (s.empty()) return {};
	const int needed = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
	if (needed <= 0) return {};
	std::wstring out(static_cast<size_t>(needed), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), needed);
	return out;
}

std::wstring GetExecutableDir() {
	std::wstring buf(MAX_PATH, L'\0');
	for (;;) {
		const DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
		if (len == 0) return {};
		if (len < buf.size() - 1) {
			buf.resize(len);
			break;
		}
		buf.resize(buf.size() * 2);
	}
	return std::filesystem::path(buf).parent_path().wstring();
}

std::wstring QueryNgxRegistryDir() {
	HKEY key = nullptr;
	if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
	                  L"SYSTEM\\CurrentControlSet\\Services\\nvlddmkm\\NGXCore",
	                  0, KEY_READ, &key) != ERROR_SUCCESS) {
		return {};
	}
	DWORD type = 0;
	DWORD size = 0;
	std::wstring result;
	if (RegQueryValueExW(key, L"NGXPath", nullptr, &type, nullptr, &size) == ERROR_SUCCESS &&
	    (type == REG_SZ || type == REG_EXPAND_SZ) && size >= sizeof(wchar_t)) {
		std::wstring raw(size / sizeof(wchar_t), L'\0');
		if (RegQueryValueExW(key, L"NGXPath", nullptr, &type,
		                     reinterpret_cast<LPBYTE>(raw.data()), &size) == ERROR_SUCCESS) {
			while (!raw.empty() && raw.back() == L'\0') raw.pop_back();
			if (type == REG_EXPAND_SZ && !raw.empty()) {
				const DWORD expandedLen = ExpandEnvironmentStringsW(raw.c_str(), nullptr, 0);
				if (expandedLen > 0) {
					std::wstring expanded(expandedLen, L'\0');
					if (ExpandEnvironmentStringsW(raw.c_str(), expanded.data(), expandedLen) > 0) {
						while (!expanded.empty() && expanded.back() == L'\0') expanded.pop_back();
						raw = std::move(expanded);
					}
				}
			}
			result = std::move(raw);
		}
	}
	RegCloseKey(key);
	return result;
}

std::wstring GetSystem32Dir() {
	std::wstring buf(MAX_PATH, L'\0');
	const UINT len = GetSystemDirectoryW(buf.data(), static_cast<UINT>(buf.size()));
	if (len == 0) return {};
	if (len >= buf.size()) {
		buf.resize(len + 1);
		const UINT len2 = GetSystemDirectoryW(buf.data(), static_cast<UINT>(buf.size()));
		if (len2 == 0) return {};
		buf.resize(len2);
	} else {
		buf.resize(len);
	}
	return buf;
}

std::wstring GetAppDataDir(const std::wstring& exeDir) {
	wchar_t localAppData[MAX_PATH] = {};
	const DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH);
	std::filesystem::path base = (len > 0 && len < MAX_PATH)
	                                 ? (std::filesystem::path(localAppData) / L"Kyty" / L"ngx")
	                                 : (std::filesystem::path(exeDir) / L"ngx_cache");
	std::error_code ec;
	std::filesystem::create_directories(base, ec);
	return base.wstring();
}

template <typename FnPtr>
bool ResolveSymbol(HMODULE mod, const char* name, FnPtr& out) noexcept {
	out = reinterpret_cast<FnPtr>(GetProcAddress(mod, name));
	return out != nullptr;
}

class Win32NgxBackend final : public INgxBackend {
public:
	~Win32NgxBackend() override {
		UnloadModule();
	}

	void SetDlssDllDir(const std::string& dlssDllDirUtf8) override {
		m_dlssDllDirUtf8 = dlssDllDirUtf8;
	}

	bool LoadCore(const std::string& explicitCoreDllPath, std::string& outStatus) override {
		if (m_module != nullptr) {
			outStatus = "already_loaded";
			return true;
		}

		std::vector<std::wstring> candidates;
		if (!explicitCoreDllPath.empty()) {
			candidates.push_back(Utf8ToWide(explicitCoreDllPath));
		}
		if (const std::wstring regDir = QueryNgxRegistryDir(); !regDir.empty()) {
			candidates.push_back((std::filesystem::path(regDir) / L"_nvngx.dll").wstring());
		}
		if (const std::wstring sysDir = GetSystem32Dir(); !sysDir.empty()) {
			candidates.push_back((std::filesystem::path(sysDir) / L"_nvngx.dll").wstring());
		}
		const std::wstring exeDir = GetExecutableDir();
		if (!exeDir.empty()) {
			candidates.push_back((std::filesystem::path(exeDir) / L"_nvngx.dll").wstring());
		}

		for (const auto& candidate : candidates) {
			if (candidate.empty()) continue;
			std::error_code ec;
			if (!std::filesystem::exists(candidate, ec)) continue;
			HMODULE h = LoadLibraryW(candidate.c_str());
			if (h != nullptr) {
				m_module      = h;
				m_coreDllPath = WideToUtf8(candidate);
				m_coreDllDir  = std::filesystem::path(candidate).parent_path().wstring();
				break;
			}
		}

		if (m_module == nullptr) {
			outStatus = "_nvngx.dll_not_found";
			return false;
		}

		// Resolve verified flat C exports from _nvngx.dll (parameter access uses NgxParameter vtable).
		ResolveSymbol(m_module, "NVSDK_NGX_VULKAN_Init_Ext2", m_api.vkInitExt2);
		ResolveSymbol(m_module, "NVSDK_NGX_VULKAN_Init_Ext", m_api.vkInitExt);
		ResolveSymbol(m_module, "NVSDK_NGX_VULKAN_Init", m_api.vkInit);
		ResolveSymbol(m_module, "NVSDK_NGX_VULKAN_Shutdown1", m_api.vkShutdown1);
		ResolveSymbol(m_module, "NVSDK_NGX_VULKAN_Shutdown", m_api.vkShutdown);
		ResolveSymbol(m_module, "NVSDK_NGX_VULKAN_GetCapabilityParameters", m_api.vkGetCapabilityParameters);
		ResolveSymbol(m_module, "NVSDK_NGX_VULKAN_AllocateParameters", m_api.vkAllocateParameters);
		ResolveSymbol(m_module, "NVSDK_NGX_VULKAN_DestroyParameters", m_api.vkDestroyParameters);
		ResolveSymbol(m_module, "NVSDK_NGX_VULKAN_CreateFeature1", m_api.vkCreateFeature1);
		ResolveSymbol(m_module, "NVSDK_NGX_VULKAN_CreateFeature", m_api.vkCreateFeature);
		ResolveSymbol(m_module, "NVSDK_NGX_VULKAN_ReleaseFeature", m_api.vkReleaseFeature);
		ResolveSymbol(m_module, "NVSDK_NGX_VULKAN_EvaluateFeature", m_api.vkEvaluateFeature);
		ResolveSymbol(m_module, "NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements", m_api.vkGetInstanceExtReqs);
		ResolveSymbol(m_module, "NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements", m_api.vkGetDeviceExtReqs);
		ResolveSymbol(m_module, "NVSDK_NGX_VULKAN_RequiredExtensions", m_api.vkRequiredExtensions);

		if (!m_api.HasMinimumRequiredExports()) {
			UnloadModule();
			outStatus = "missing_ngx_c_exports";
			return false;
		}

		// Prepare search paths for nvngx_dlss.dll: optional KYTY_DLSS_DLL_DIR, EXE dir, AppData dir, DriverStore/core dir.
		m_appDataDir = GetAppDataDir(exeDir);
		m_searchDirs = BuildDlssSearchDirs(m_dlssDllDirUtf8, exeDir, m_appDataDir, m_coreDllDir, true);
		m_searchDirPtrs.clear();
		for (const auto& d : m_searchDirs) {
			m_searchDirPtrs.push_back(d.c_str());
		}

		outStatus = "loaded";
		return true;
	}

	std::vector<std::string> GetRequiredInstanceExtensions() override {
		std::vector<std::string> result = {
		    "VK_KHR_get_physical_device_properties2",
		};
		auto addUnique = [&result](const char* extName) {
			if (extName == nullptr || extName[0] == '\0') return;
			std::string s(extName);
			if (std::find(result.begin(), result.end(), s) == result.end()) {
				result.push_back(std::move(s));
			}
		};
		if (m_module == nullptr) {
			return result;
		}
		if (m_api.vkRequiredExtensions != nullptr) {
			uint32_t     instCount = 0;
			const char** instExts  = nullptr;
			uint32_t     devCount  = 0;
			const char** devExts   = nullptr;
			if (Abi::NgxSucceeded(m_api.vkRequiredExtensions(&instCount, &instExts, &devCount, &devExts)) &&
			    instExts != nullptr) {
				for (uint32_t i = 0; i < instCount; ++i) {
					addUnique(instExts[i]);
				}
			}
		}
		return result;
	}

	std::vector<std::string> GetRequiredDeviceExtensions(VkInstance /*instance*/, VkPhysicalDevice /*phys*/) override {
		std::vector<std::string> result = {
		    "VK_NVX_binary_import",
		    "VK_NVX_image_view_handle",
		    "VK_KHR_push_descriptor",
		};
		auto addUnique = [&result](const char* extName) {
			if (extName == nullptr || extName[0] == '\0') return;
			// Skip promoted Vulkan 1.2 core extension already enabled via PhysicalDeviceVulkan12Features.
			if (std::strcmp(extName, "VK_KHR_buffer_device_address") == 0) return;
			std::string s(extName);
			if (std::find(result.begin(), result.end(), s) == result.end()) {
				result.push_back(std::move(s));
			}
		};
		if (m_module == nullptr) {
			return result;
		}
		if (m_api.vkRequiredExtensions != nullptr) {
			uint32_t     instCount = 0;
			const char** instExts  = nullptr;
			uint32_t     devCount  = 0;
			const char** devExts   = nullptr;
			if (Abi::NgxSucceeded(m_api.vkRequiredExtensions(&instCount, &instExts, &devCount, &devExts)) &&
			    devExts != nullptr) {
				for (uint32_t i = 0; i < devCount; ++i) {
					addUnique(devExts[i]);
				}
			}
		}
		return result;
	}

	bool Initialize(VkInstance instance, VkPhysicalDevice phys, VkDevice device, std::string& outStatus) override {
		if (m_module == nullptr) {
			outStatus = "module_not_loaded";
			return false;
		}
		m_device = device;

		Abi::NgxFeatureCommonInfo featureCommonInfo {};
		if (!m_searchDirPtrs.empty()) {
			featureCommonInfo.pathListInfo.path   = m_searchDirPtrs.data();
			featureCommonInfo.pathListInfo.length = static_cast<unsigned int>(m_searchDirPtrs.size());
		}
		Abi::NgxFeatureCommonInfo* pFeatureInfo = !m_searchDirPtrs.empty() ? &featureCommonInfo : nullptr;

		Abi::NgxResult rc = Abi::kNgxResultFail;
		if (m_api.vkInitExt2 != nullptr) {
			rc = m_api.vkInitExt2(kKytyNgxAppId, m_appDataDir.c_str(), instance, phys, device,
			                      nullptr, nullptr, Abi::kNgxVersionApi, pFeatureInfo);
		} else if (m_api.vkInitExt != nullptr) {
			rc = m_api.vkInitExt(kKytyNgxAppId, m_appDataDir.c_str(), instance, phys, device,
			                     Abi::kNgxVersionApi, pFeatureInfo);
		} else if (m_api.vkInit != nullptr) {
			rc = m_api.vkInit(kKytyNgxAppId, m_appDataDir.c_str(), instance, phys, device,
			                  Abi::kNgxVersionApi);
		}
		if (!Abi::NgxSucceeded(rc)) {
			char buf[64];
			std::snprintf(buf, sizeof(buf), "ngx_init_rc=0x%08x", rc);
			outStatus = buf;
			return false;
		}
		m_ngxInitialized = true;

		if (m_api.vkGetCapabilityParameters != nullptr) {
			rc = m_api.vkGetCapabilityParameters(&m_params);
		} else {
			rc = m_api.vkAllocateParameters(&m_params);
		}
		if (!Abi::NgxSucceeded(rc) || m_params == nullptr) {
			outStatus = "ngx_params_alloc_failed";
			Shutdown(device);
			return false;
		}

		int32_t dlssAvailable = 0;
		const Abi::NgxResult availRc = m_params->Get(Abi::kParamSuperSamplingAvailable, &dlssAvailable);
		if (!Abi::NgxSucceeded(availRc)) {
			// Fallback: if query key unavailable, check FeatureInitResult or assume available if feature creates.
			dlssAvailable = 1;
		}
		m_available = (dlssAvailable != 0);
		if (!m_available) {
			int32_t featInitRes = 0;
			m_params->Get(Abi::kParamSuperSamplingFeatureInitRes, &featInitRes);
			char buf[96];
			std::snprintf(buf, sizeof(buf), "dlss_not_available_feat_rc=0x%08x",
			              static_cast<uint32_t>(featInitRes));
			outStatus = buf;
		} else {
			outStatus = "dlss_ready";
		}
		return m_available;
	}

	void Shutdown(VkDevice device) override {
		if (m_params != nullptr && m_api.vkDestroyParameters != nullptr) {
			m_api.vkDestroyParameters(m_params);
			m_params = nullptr;
		}
		if (m_ngxInitialized) {
			if (m_api.vkShutdown1 != nullptr) {
				m_api.vkShutdown1(device);
			} else if (m_api.vkShutdown != nullptr) {
				m_api.vkShutdown();
			}
			m_ngxInitialized = false;
		}
		m_device    = nullptr;
		m_available = false;
	}

	[[nodiscard]] bool IsAvailable() const noexcept override { return m_available; }
	[[nodiscard]] std::string CoreDllPath() const override { return m_coreDllPath; }

	Abi::NgxHandle* CreateDlssFeature(VkCommandBuffer cmdBuf, const DlssFeatureKey& key) override {
		if (!m_available || m_params == nullptr || (m_api.vkCreateFeature1 == nullptr && m_api.vkCreateFeature == nullptr)) {
			return nullptr;
		}
		m_params->Set(Abi::kParamCreationNodeMask, static_cast<unsigned int>(1u));
		m_params->Set(Abi::kParamVisibilityNodeMask, static_cast<unsigned int>(1u));
		m_params->Set(Abi::kParamWidth, static_cast<unsigned int>(key.maxRenderWidth));
		m_params->Set(Abi::kParamHeight, static_cast<unsigned int>(key.maxRenderHeight));
		m_params->Set(Abi::kParamOutWidth, static_cast<unsigned int>(key.upscaleWidth));
		m_params->Set(Abi::kParamOutHeight, static_cast<unsigned int>(key.upscaleHeight));
		m_params->Set(Abi::kParamPerfQualityValue, static_cast<int>(ToNgxPerfQuality(key.quality)));
		m_params->Set(Abi::kParamDlssCreateFlags, static_cast<int>(key.featureFlags));

		Abi::NgxHandle* handle = nullptr;
		const Abi::NgxResult rc = (m_api.vkCreateFeature1 != nullptr && m_device != nullptr)
		                              ? m_api.vkCreateFeature1(m_device, cmdBuf, Abi::NgxFeature::SuperSampling, m_params, &handle)
		                              : m_api.vkCreateFeature(cmdBuf, Abi::NgxFeature::SuperSampling, m_params, &handle);
		if (!Abi::NgxSucceeded(rc) || handle == nullptr) {
			if (m_createFailLogs < 5u) {
				++m_createFailLogs;
				std::fprintf(stderr, "DLSS_NGX create_failed rc=0x%08x max=%ux%u out=%ux%u q=%s flags=0x%x\n",
				             rc, key.maxRenderWidth, key.maxRenderHeight, key.upscaleWidth, key.upscaleHeight,
				             QualityName(key.quality), static_cast<unsigned>(key.featureFlags));
			}
			return nullptr;
		}
		return handle;
	}

	bool ReleaseDlssFeature(Abi::NgxHandle* handle) override {
		if (handle == nullptr || m_api.vkReleaseFeature == nullptr) {
			return false;
		}
		return Abi::NgxSucceeded(m_api.vkReleaseFeature(handle));
	}

	bool EvaluateDlssFeature(Abi::NgxHandle* handle, const DlssEvaluateRequest& req) override {
		if (!m_available || handle == nullptr || m_params == nullptr || m_api.vkEvaluateFeature == nullptr) {
			return false;
		}

		auto makeNgxRes = [](const DlssResourceBinding& b) {
			Abi::NgxResourceVk r {};
			r.type                                    = Abi::NgxResourceType::ImageView;
			r.readWrite                               = b.readWrite;
			r.resource.imageViewInfo.imageView        = b.imageView;
			r.resource.imageViewInfo.image            = b.image;
			r.resource.imageViewInfo.subresourceRange = b.subresourceRange;
			r.resource.imageViewInfo.format           = b.format;
			r.resource.imageViewInfo.width            = b.width;
			r.resource.imageViewInfo.height           = b.height;
			return r;
		};

		Abi::NgxResourceVk colorRes  = makeNgxRes(req.color);
		Abi::NgxResourceVk depthRes  = makeNgxRes(req.depth);
		Abi::NgxResourceVk mvRes     = makeNgxRes(req.motionVectors);
		Abi::NgxResourceVk outputRes = makeNgxRes(req.output);

		m_params->Set(Abi::kParamColor, static_cast<void*>(&colorRes));
		m_params->Set(Abi::kParamDepth, static_cast<void*>(&depthRes));
		m_params->Set(Abi::kParamMotionVectors, static_cast<void*>(&mvRes));
		m_params->Set(Abi::kParamOutput, static_cast<void*>(&outputRes));
		m_params->Set(Abi::kParamJitterOffsetX, req.params.jitterOffsetX);
		m_params->Set(Abi::kParamJitterOffsetY, req.params.jitterOffsetY);
		m_params->Set(Abi::kParamMVScaleX, req.params.mvecScaleX);
		m_params->Set(Abi::kParamMVScaleY, req.params.mvecScaleY);
		m_params->Set(Abi::kParamReset, req.params.reset ? 1 : 0);
		m_params->Set(Abi::kParamSharpness, req.sharpness);
		m_params->Set(Abi::kParamPreExposure, 1.0f);
		m_params->Set(Abi::kParamRenderSubrectWidth, static_cast<unsigned int>(req.params.renderWidth));
		m_params->Set(Abi::kParamRenderSubrectHeight, static_cast<unsigned int>(req.params.renderHeight));
		m_params->Set(Abi::kParamColorSubrectBaseX, static_cast<unsigned int>(0u));
		m_params->Set(Abi::kParamColorSubrectBaseY, static_cast<unsigned int>(0u));
		m_params->Set(Abi::kParamDepthSubrectBaseX, static_cast<unsigned int>(0u));
		m_params->Set(Abi::kParamDepthSubrectBaseY, static_cast<unsigned int>(0u));
		m_params->Set(Abi::kParamMVSubrectBaseX, static_cast<unsigned int>(0u));
		m_params->Set(Abi::kParamMVSubrectBaseY, static_cast<unsigned int>(0u));
		m_params->Set(Abi::kParamOutSubrectBaseX, static_cast<unsigned int>(0u));
		m_params->Set(Abi::kParamOutSubrectBaseY, static_cast<unsigned int>(0u));

		const Abi::NgxResult rc = m_api.vkEvaluateFeature(req.cmdBuffer, handle, m_params, nullptr);
		if (!Abi::NgxSucceeded(rc)) {
			if (m_evalFailLogs < 5u) {
				++m_evalFailLogs;
				std::fprintf(stderr, "DLSS_NGX eval_failed rc=0x%08x render=%ux%u upscale=%ux%u\n",
				             rc, req.params.renderWidth, req.params.renderHeight,
				             req.params.upscaleWidth, req.params.upscaleHeight);
			}
			return false;
		}
		return true;
	}

private:
	void UnloadModule() {
		if (m_module != nullptr) {
			FreeLibrary(m_module);
			m_module = nullptr;
		}
		m_api = {};
	}

	HMODULE                     m_module         = nullptr;
	VkDevice                    m_device         = nullptr;
	Abi::NgxExportTable         m_api {};
	Abi::NgxParameter*          m_params         = nullptr;
	bool                        m_ngxInitialized = false;
	bool                        m_available      = false;
	uint32_t                    m_createFailLogs = 0;
	uint32_t                    m_evalFailLogs   = 0;
	std::string                 m_coreDllPath;
	std::string                 m_dlssDllDirUtf8;
	std::wstring                m_coreDllDir;
	std::wstring                m_appDataDir;
	std::vector<std::wstring>   m_searchDirs;
	std::vector<const wchar_t*> m_searchDirPtrs;
};

#else

// Cross-platform non-Windows stub (no Windows DLL loading on Linux/macOS).
class NullNgxBackend final : public INgxBackend {
public:
	bool LoadCore(const std::string&, std::string& outStatus) override {
		outStatus = "unsupported_platform";
		return false;
	}
	std::vector<std::string> GetRequiredInstanceExtensions() override { return {}; }
	std::vector<std::string> GetRequiredDeviceExtensions(VkInstance, VkPhysicalDevice) override { return {}; }
	bool Initialize(VkInstance, VkPhysicalDevice, VkDevice, std::string& outStatus) override {
		outStatus = "unsupported_platform";
		return false;
	}
	void Shutdown(VkDevice) override {}
	[[nodiscard]] bool IsAvailable() const noexcept override { return false; }
	[[nodiscard]] std::string CoreDllPath() const override { return {}; }
	Abi::NgxHandle* CreateDlssFeature(VkCommandBuffer, const DlssFeatureKey&) override { return nullptr; }
	bool ReleaseDlssFeature(Abi::NgxHandle*) override { return false; }
	bool EvaluateDlssFeature(Abi::NgxHandle*, const DlssEvaluateRequest&) override { return false; }
};

#endif

struct CapturedSlot {
	ImageId       imageId {};
	vk::ImageView imageView = nullptr;
	ImageViewInfo viewInfo {};
};

struct BridgeRuntimeState {
	DlssConfig                   config;
	std::shared_ptr<INgxBackend> backend;
	std::mutex                   sessionMutex;
	DlssSessionManager           session;
	DlssDispatchStateMachine     stateMachine;
	CapturedSlot                 depthSlot {};
	CapturedSlot                 mvSlot {};
	CapturedSlot                 colorSlot {};
	std::atomic<uint32_t>        asyncEvalFailures {0};
	std::atomic<bool>            fallbackActive {false};
	uint64_t                     evalAttemptCount = 0;
	uint64_t                     evalSuccessCount = 0;
	bool                         configured = false;
	bool                         deferWired = false;

	void EnsureConfigured() {
		if (configured) return;
		config = ReadDlssConfig();
#if defined(_WIN32)
		backend = std::make_shared<Win32NgxBackend>();
#else
		backend = std::make_shared<NullNgxBackend>();
#endif
		session.Configure(config, backend);
		configured = true;
	}
};

BridgeRuntimeState& State() {
	static BridgeRuntimeState s;
	s.EnsureConfigured();
	return s;
}

void TriggerFallback(BridgeRuntimeState& st, const char* reason) noexcept {
	if (!st.fallbackActive.exchange(true, std::memory_order_acq_rel)) {
		std::fprintf(stderr, "DLSS_FALLBACK reason=%s\n", reason);
		std::fflush(stderr);
	}
}

[[nodiscard]] bool IsFallbackActive(const BridgeRuntimeState& st) noexcept {
	return st.fallbackActive.load(std::memory_order_acquire) ||
	       st.asyncEvalFailures.load(std::memory_order_acquire) >= 1u;
}

void ClearCapturedFrame(BridgeRuntimeState& st) noexcept {
	st.stateMachine.CancelFrame();
	st.depthSlot = {};
	st.mvSlot    = {};
	st.colorSlot = {};
}

void RunDlssEvaluatePacket(const void* blob) {
	DlssEvaluateRequest req {};
	std::memcpy(&req, blob, sizeof(DlssEvaluateRequest));
	auto& st = State();
	std::lock_guard lock(st.sessionMutex);
	if (!st.session.Evaluate(req)) {
		st.asyncEvalFailures.fetch_add(1u, std::memory_order_release);
		TriggerFallback(st, "async_evaluate_failed");
	}
}

bool IsValidDepthFormat(vk::Format fmt) noexcept {
	return fmt == vk::Format::eD32Sfloat || fmt == vk::Format::eD32SfloatS8Uint || fmt == vk::Format::eR32Sfloat;
}

bool IsValidMvFormat(vk::Format fmt) noexcept {
	return fmt == vk::Format::eR16G16Sfloat || fmt == vk::Format::eR32G32Sfloat;
}

bool IsValidHdrColorFormat(vk::Format fmt) noexcept {
	return fmt == vk::Format::eR16G16B16A16Sfloat;
}

bool ReadFsr3ConstantsNonBlocking(RenderContext& context, const PreparedBindings& bindings,
                                  std::array<uint8_t, kFsr3ConstantsSizeBytes>& outBytes) noexcept {
	if (bindings.buffer_sources.empty()) {
		return false;
	}
	const auto& bs = bindings.buffer_sources[0];
	const uint32_t byteOffset = bindings.shader_data.empty() ? 0u : (bindings.shader_data[0] & 0xFFu);
	if (bs.address == 0 || bs.size < static_cast<uint64_t>(byteOffset) + kFsr3ConstantsSizeBytes) {
		return false;
	}

	const uint64_t addr = bs.address + byteOffset;
	auto&          bufCache = context.GetBufferCache();
	if (!bufCache.IsRegionGpuModified(addr, kFsr3ConstantsSizeBytes)) {
		std::memcpy(outBytes.data(), reinterpret_cast<const void*>(addr), kFsr3ConstantsSizeBytes);
		return true;
	}

	// Non-blocking fallback when marked GPU-modified: read only if direct or host-mapped; never trigger GPU readback.
	if (bs.id) {
		Buffer& host = bufCache.GetBuffer(bs.id);
		if (host.IsDirect()) {
			std::memcpy(outBytes.data(), reinterpret_cast<const void*>(addr), kFsr3ConstantsSizeBytes);
			return true;
		}
		const auto mapped = host.Mapped();
		if (!mapped.empty() && addr >= host.CpuAddress()) {
			const uint64_t rel = addr - host.CpuAddress();
			if (rel + kFsr3ConstantsSizeBytes <= mapped.size()) {
				std::memcpy(outBytes.data(), mapped.data() + rel, kFsr3ConstantsSizeBytes);
				return true;
			}
		}
	}
	return false;
}

ImageSubresourceRange ToKytyRange(const ImageViewInfo& vi) noexcept {
	return ImageSubresourceRange {
	    .base_level  = vi.base_level,
	    .level_count = vi.level_count,
	    .base_layer  = vi.base_layer,
	    .layer_count = vi.layer_count,
	};
}

DlssResourceBinding MakeResourceBinding(const Image& img, vk::ImageView view, const ImageViewInfo& vi,
                                        bool readWrite) noexcept {
	DlssResourceBinding b {};
	b.image                           = static_cast<VkImage>(img.backing.image);
	b.imageView                       = static_cast<VkImageView>(view);
	b.format                          = static_cast<VkFormat>(vi.format);
	b.width                           = img.info.extent.width;
	b.height                          = img.info.extent.height;
	b.subresourceRange.aspectMask     = static_cast<VkFlags>(vi.aspect);
	b.subresourceRange.baseMipLevel   = vi.base_level;
	b.subresourceRange.levelCount     = vi.level_count;
	b.subresourceRange.baseArrayLayer = vi.base_layer;
	b.subresourceRange.layerCount     = vi.layer_count;
	b.readWrite                       = readWrite;
	return b;
}

} // namespace

bool WantsNgx() noexcept {
	// Decision 2-A: strict mutual exclusion when Streamline owns the Vulkan interposer / DLSS pipeline.
	if (Libs::Graphics::StreamlineDlss::FgRequested() ||
	    Libs::Graphics::StreamlineDlss::IsInitialized()) {
		return false;
	}
	return State().config.WantsNgx();
}

void* ReservePreInitGuard(uint64_t address, size_t size) noexcept {
#if defined(_WIN32)
	auto* list = new std::vector<void*>();
	const uint64_t end = address + static_cast<uint64_t>(size);
	uint64_t cur = address;
	while (cur < end) {
		MEMORY_BASIC_INFORMATION mbi {};
		if (VirtualQuery(reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(cur)), &mbi, sizeof(mbi)) == 0) {
			break;
		}
		const uint64_t base = reinterpret_cast<uint64_t>(mbi.BaseAddress);
		const uint64_t regEnd = std::min<uint64_t>(end, base + static_cast<uint64_t>(mbi.RegionSize));
		if (mbi.State == MEM_FREE && regEnd > cur) {
			const uint64_t aStart = (cur + 0xFFFFull) & ~0xFFFFull;
			const uint64_t aEnd   = regEnd & ~0xFFFFull;
			if (aEnd > aStart) {
				if (void* p = VirtualAlloc(reinterpret_cast<LPVOID>(static_cast<uintptr_t>(aStart)),
				                           static_cast<SIZE_T>(aEnd - aStart), MEM_RESERVE, PAGE_NOACCESS);
				    p != nullptr) {
					list->push_back(p);
				}
			}
		}
		if (regEnd <= cur) break;
		cur = regEnd;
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
		for (void* p : *list) {
			VirtualFree(p, 0, MEM_RELEASE);
		}
		delete list;
	}
#else
	(void)guard;
#endif
}

static bool DlssSafeFallbackEnabled() noexcept {
	static const bool enabled = [] {
		const char* v = std::getenv("KYTY_DLSS_SAFE_FALLBACK");
		return v == nullptr || v[0] != '0';
	}();
	return enabled;
}

bool ShouldSkipComputeBeforeBindings(uint64_t shader_hash) noexcept {
	if (Libs::Graphics::StreamlineDlss::FgRequested() ||
	    Libs::Graphics::StreamlineDlss::IsInitialized()) {
		return false;
	}
	auto& st = State();
	if (!st.config.WantsNgx()) {
		return false;
	}
	if (IsFallbackActive(st) || DlssSafeFallbackEnabled()) {
		return false;
	}
	return st.stateMachine.ShouldSkipBeforeBindings(shader_hash, st.config, st.session.IsFeatureConfirmed());
}

void AppendInstanceExtensions(std::vector<const char*>&                   /*required*/,
                              const std::vector<vk::ExtensionProperties>& /*available*/) {
	// Vulkan 1.3 core already includes VK_KHR_get_physical_device_properties2; avoid loading _nvngx.dll before vkCreateDevice.
}

void AppendDeviceExtensions(vk::Instance /*instance*/, vk::PhysicalDevice /*physical_device*/,
                            uint32_t vendor_id, std::vector<const char*>& device_extensions,
                            const std::vector<vk::ExtensionProperties>& available) {
	auto& st = State();
	if (!st.config.WantsNgx() || !IsNvidiaVendor(vendor_id)) {
		return;
	}
	static constexpr std::array<const char*, 3> kNgxDeviceExts = {
	    "VK_NVX_binary_import",
	    "VK_NVX_image_view_handle",
	    "VK_KHR_push_descriptor",
	};
	std::string addedList;
	for (const char* name : kNgxDeviceExts) {
		if (HasExtensionName(available, name) && !ContainsExtensionName(device_extensions, name)) {
			device_extensions.push_back(name);
			if (!addedList.empty()) addedList.push_back(',');
			addedList += name;
		}
	}
	if (!addedList.empty()) {
		std::fprintf(stderr, "DLSS_NGX device_exts=%s\n", addedList.c_str());
		std::fflush(stderr);
	}
}

void Initialize(vk::Instance instance, vk::PhysicalDevice physical_device, vk::Device device) {
	auto& st = State();
	if (!st.config.WantsNgx()) {
		return;
	}
	const auto props = physical_device.getProperties();
	if (!IsNvidiaVendor(props.vendorID)) {
		std::fprintf(stderr, "DLSS_NGX status=skipped reason=non_nvidia_vendor vendor_id=0x%04x available=0\n",
		             props.vendorID);
		std::fflush(stderr);
		return;
	}
	st.session.Initialize(static_cast<VkInstance>(instance),
	                      static_cast<VkPhysicalDevice>(physical_device),
	                      static_cast<VkDevice>(device));
}

void Shutdown(vk::Device device) {
	CommandRecorder::DrainBeforeDestroy();
	auto& st = State();
	st.stateMachine.Reset();
	std::lock_guard lock(st.sessionMutex);
	st.session.Shutdown(static_cast<VkDevice>(device));
}

static uint64_t TestFailAtEvalNumber() noexcept {
	static const uint64_t n = []() -> uint64_t {
		const char* v = std::getenv("KYTY_TEST_DLSS_FAIL_AT_EVAL");
		if (v == nullptr || v[0] == '\0') return 0;
		char* end = nullptr;
		const unsigned long long parsed = std::strtoull(v, &end, 10);
		return (end != v && (end == nullptr || *end == '\0')) ? static_cast<uint64_t>(parsed) : 0;
	}();
	return n;
}

DispatchOutcome TryHandleComputeDispatch(RenderContext& context, CommandBuffer& buffer,
                                         vk::CommandBuffer vk_buffer, uint64_t shader_hash,
                                         const PreparedBindings& bindings) {
	if (Libs::Graphics::StreamlineDlss::IsInitialized()) {
		return DispatchOutcome::NotHandled;
	}
	auto& st = State();
	if (!st.config.WantsNgx()) {
		return DispatchOutcome::NotHandled;
	}
	if (IsFallbackActive(st)) {
		ClearCapturedFrame(st);
		st.stateMachine.Reset();
		return DispatchOutcome::NotHandled;
	}

	// Fast reject for all non-FSR3 compute shaders.
	if (shader_hash != kHashFsr3PrepareInputs &&
	    shader_hash != kHashFsr3PrepareReactivity &&
	    shader_hash != kHashFsr3LumaInstability &&
	    shader_hash != kHashFsr3Accumulate) {
		return DispatchOutcome::NotHandled;
	}

	const bool featureConfirmed = st.session.IsFeatureConfirmed();

	if (shader_hash == kHashFsr3PrepareInputs) {
		// Always clear stale capture before any early return so a broken frame never leaks into ACCUMULATE.
		ClearCapturedFrame(st);
		if (bindings.images.size() < 4u) {
			return DispatchOutcome::NotHandled;
		}
		const auto& depthBind = bindings.images[0];
		const auto& mvBind    = bindings.images[1];
		const auto& colorBind = bindings.images[3];
		if (!depthBind.image_id || !mvBind.image_id || !colorBind.image_id ||
		    !IsValidDepthFormat(depthBind.desc.view_info.format) ||
		    !IsValidMvFormat(mvBind.desc.view_info.format) ||
		    !IsValidHdrColorFormat(colorBind.desc.view_info.format)) {
			return DispatchOutcome::NotHandled;
		}

		std::array<uint8_t, kFsr3ConstantsSizeBytes> cbBytes {};
		if (!ReadFsr3ConstantsNonBlocking(context, bindings, cbBytes)) {
			return DispatchOutcome::NotHandled;
		}

		const DispatchAction action =
		    st.stateMachine.OnDispatch(shader_hash, st.config, st.session.IsReady(), cbBytes, {}, featureConfirmed);
		if (st.stateMachine.IsFrameActive()) {
			st.depthSlot = {depthBind.image_id, depthBind.image_view, depthBind.desc.view_info};
			st.mvSlot    = {mvBind.image_id, mvBind.image_view, mvBind.desc.view_info};
			st.colorSlot = {colorBind.image_id, colorBind.image_view, colorBind.desc.view_info};
		}
		// DLFAIL (ASTRA-63): keep FSR3 prepare passes running under safe fallback so a late NGX failure
		// on ACCUMULATE falls back to valid FSR3 inputs in the very same frame.
		if (DlssSafeFallbackEnabled()) {
			return DispatchOutcome::NotHandled;
		}
		return action == DispatchAction::Skip ? DispatchOutcome::Handled : DispatchOutcome::NotHandled;
	}

	if (shader_hash == kHashFsr3PrepareReactivity || shader_hash == kHashFsr3LumaInstability) {
		const auto action =
		    st.stateMachine.OnDispatch(shader_hash, st.config, st.session.IsReady(), {}, {}, featureConfirmed);
		if (DlssSafeFallbackEnabled()) {
			return DispatchOutcome::NotHandled;
		}
		return action == DispatchAction::Skip ? DispatchOutcome::Handled : DispatchOutcome::NotHandled;
	}

	if (shader_hash == kHashFsr3Accumulate) {
		if (bindings.images.size() <= 9u) {
			ClearCapturedFrame(st);
			st.stateMachine.OnDispatch(shader_hash, st.config, false, {}, {}, false);
			return DispatchOutcome::NotHandled;
		}
		const auto& outBind = bindings.images[9];
		if (!outBind.image_id || !IsValidHdrColorFormat(outBind.desc.view_info.format)) {
			ClearCapturedFrame(st);
			st.stateMachine.OnDispatch(shader_hash, st.config, false, {}, {}, false);
			return DispatchOutcome::NotHandled;
		}

		const DispatchAction action =
		    st.stateMachine.OnDispatch(shader_hash, st.config, st.session.IsReady(), {}, {}, featureConfirmed);
		if (action != DispatchAction::EvaluateDlss) {
			ClearCapturedFrame(st);
			return DispatchOutcome::NotHandled;
		}

		auto& texCache = context.GetTextureCache();
		auto tryGetLive = [&texCache](ImageId id) -> Image* {
			const Image* probe = texCache.AuditImage(id);
			if (probe == nullptr || !probe->registered || probe->info.data.Empty() || probe->backing.image == nullptr) {
				return nullptr;
			}
			return &texCache.GetImage(id);
		};
		auto* depthImg  = tryGetLive(st.depthSlot.imageId);
		auto* mvImg     = tryGetLive(st.mvSlot.imageId);
		auto* colorImg  = tryGetLive(st.colorSlot.imageId);
		auto* outputImg = tryGetLive(outBind.image_id);
		if (depthImg == nullptr || mvImg == nullptr || colorImg == nullptr || outputImg == nullptr) {
			// Safe fallback if any captured ImageId was evicted/recreated between PREPARE-INPUTS and ACCUMULATE.
			ClearCapturedFrame(st);
			return DispatchOutcome::NotHandled;
		}

		// Strict TextureCache-coherent layout transitions via Image::Transit (descriptors.cpp:6277 convention).
		const auto depthLayout = depthImg->info.IsDepth() ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
		                                                  : vk::ImageLayout::eShaderReadOnlyOptimal;
		depthImg->Transit(depthLayout, vk::AccessFlagBits2::eShaderRead,
		                  ToKytyRange(st.depthSlot.viewInfo), vk_buffer);
		mvImg->Transit(vk::ImageLayout::eShaderReadOnlyOptimal, vk::AccessFlagBits2::eShaderRead,
		               ToKytyRange(st.mvSlot.viewInfo), vk_buffer);
		colorImg->Transit(vk::ImageLayout::eShaderReadOnlyOptimal, vk::AccessFlagBits2::eShaderRead,
		                  ToKytyRange(st.colorSlot.viewInfo), vk_buffer);
		outputImg->Transit(vk::ImageLayout::eGeneral,
		                   vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
		                   ToKytyRange(outBind.desc.view_info), vk_buffer);

		// Wire deferred handle release once to CommandScheduler so old handles are freed after in-flight GPU work.
		if (!st.deferWired) {
			auto* scheduler = &context.GetCommandScheduler();
			st.session.SetDeferredScheduler([scheduler](std::function<void()> fn) {
				scheduler->DeferOperation([f = std::move(fn)]() mutable { f(); });
			});
			st.deferWired = true;
		}

		DlssEvaluateRequest req {};
		req.cmdBuffer     = static_cast<VkCommandBuffer>(vk_buffer);
		req.params        = st.stateMachine.CapturedParams();
		req.color         = MakeResourceBinding(*colorImg, st.colorSlot.imageView, st.colorSlot.viewInfo, false);
		req.depth         = MakeResourceBinding(*depthImg, st.depthSlot.imageView, st.depthSlot.viewInfo, false);
		req.motionVectors = MakeResourceBinding(*mvImg, st.mvSlot.imageView, st.mvSlot.viewInfo, false);
		req.output        = MakeResourceBinding(*outputImg, outBind.image_view, outBind.desc.view_info, true);

		// DLFAIL (ASTRA-63): never mark outputImg as GPU-modified before NGX Evaluate succeeds.
		// Drain worker recording and evaluate synchronously so both first-frame and late N-th frame NGX failures
		// trigger immediate fallback, reset potentially clobbered Vulkan state/history, and restore stock FSR3.
		if (CommandRecorder::RecordedByWorker(vk_buffer)) {
			CommandRecorder::DrainBeforeDestroy();
		}
		st.evalAttemptCount++;
		const uint64_t failAt = TestFailAtEvalNumber();
		bool           evalOk = false;
		{
			std::lock_guard lock(st.sessionMutex);
			if (failAt != 0 && st.evalAttemptCount == failAt) {
				evalOk = false;
			} else {
				evalOk = st.session.Evaluate(req);
			}
		}
		if (!evalOk) {
			const uint64_t prevOk = st.evalSuccessCount;
			TriggerFallback(st, (failAt != 0 && st.evalAttemptCount == failAt) ? "injected_evaluate_failed"
			                                                                   : "evaluate_failed");
			// Barrier after potentially partial NGX commands before clearing/restoring resources.
			const vk::MemoryBarrier2 failBarrier {
			    .srcStageMask  = vk::PipelineStageFlagBits2::eAllCommands,
			    .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite | vk::AccessFlagBits2::eMemoryRead,
			    .dstStageMask  = vk::PipelineStageFlagBits2::eTransfer | vk::PipelineStageFlagBits2::eComputeShader,
			    .dstAccessMask = vk::AccessFlagBits2::eTransferWrite | vk::AccessFlagBits2::eShaderRead |
			                     vk::AccessFlagBits2::eShaderWrite,
			};
			const vk::DependencyInfo failDep {
			    .memoryBarrierCount = 1u,
			    .pMemoryBarriers    = &failBarrier,
			};
			vk_buffer.pipelineBarrier2(failDep);

			// Clear outputImg (and on late N-th frame failure, clear stale FSR3 RW history images except inputs)
			// so stock FSR3 ACCUMULATE never blends against partial NGX writes or stale temporal history.
			const vk::ClearColorValue zeroColor {std::array<float, 4> {0.0f, 0.0f, 0.0f, 0.0f}};
			const auto                clearImage = [&](Image* img, const ImageViewInfo& vi) {
                if (img == nullptr || img->info.IsDepth() || img->backing.image == nullptr) return;
                img->Transit(vk::ImageLayout::eGeneral, vk::AccessFlagBits2::eTransferWrite, ToKytyRange(vi),
                             vk_buffer);
                const vk::ImageSubresourceRange rng {
                    .aspectMask     = vk::ImageAspectFlagBits::eColor,
                    .baseMipLevel   = vi.base_level,
                    .levelCount     = vi.level_count,
                    .baseArrayLayer = vi.base_layer,
                    .layerCount     = vi.layer_count,
                };
                vk_buffer.clearColorImage(img->backing.image, vk::ImageLayout::eGeneral, zeroColor, rng);
            };
			clearImage(outputImg, outBind.desc.view_info);
			uint32_t clearedHistory = 0;
			if (prevOk > 0) {
				for (size_t i = 0; i < bindings.images.size(); ++i) {
					const auto& bi = bindings.images[i];
					if (!bi.image_id || bi.image_id == outBind.image_id || bi.image_id == st.colorSlot.imageId ||
					    bi.image_id == st.depthSlot.imageId || bi.image_id == st.mvSlot.imageId) {
						continue;
					}
					if (auto* histImg = tryGetLive(bi.image_id);
					    histImg != nullptr && !histImg->info.IsDepth() &&
					    (bi.desc.view_info.format == vk::Format::eR16G16B16A16Sfloat ||
					     bi.desc.view_info.format == vk::Format::eR32G32B32A32Sfloat ||
					     bi.desc.view_info.format == vk::Format::eR16G16Sfloat ||
					     bi.desc.view_info.format == vk::Format::eR16Sfloat)) {
						clearImage(histImg, bi.desc.view_info);
						clearedHistory++;
					}
				}
			}
			const vk::MemoryBarrier2 postClearBarrier {
			    .srcStageMask  = vk::PipelineStageFlagBits2::eTransfer,
			    .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
			    .dstStageMask  = vk::PipelineStageFlagBits2::eComputeShader,
			    .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
			};
			const vk::DependencyInfo postClearDep {
			    .memoryBarrierCount = 1u,
			    .pMemoryBarriers    = &postClearBarrier,
			};
			vk_buffer.pipelineBarrier2(postClearDep);

			// Invalidate cached graphics/dynamic state that NGX may have modified before returning failure.
			buffer.InvalidateGraphicsState();
			context.GetCommandScheduler().GetDynamicState().Invalidate();
			ClearCapturedFrame(st);
			st.stateMachine.Reset();
			std::fprintf(stderr, "DLSS_FALLBACK_RECOVERY attempt=%llu prev_ok=%llu cleared_history=%u\n",
			             static_cast<unsigned long long>(st.evalAttemptCount),
			             static_cast<unsigned long long>(prevOk), clearedHistory);
			std::fflush(stderr);
			return DispatchOutcome::FallbackRestoreNeeded;
		}
		st.evalSuccessCount++;

		// Compute memory barrier so Frame>Postprocessing (CS/DRAW) sees DLSS output writes.
		const vk::MemoryBarrier2 postBarrier {
		    .srcStageMask  = vk::PipelineStageFlagBits2::eComputeShader,
		    .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
		    .dstStageMask  = vk::PipelineStageFlagBits2::eComputeShader | vk::PipelineStageFlagBits2::eFragmentShader,
		    .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
		};
		const vk::DependencyInfo depInfo {
		    .memoryBarrierCount = 1u,
		    .pMemoryBarriers    = &postBarrier,
		};
		vk_buffer.pipelineBarrier2(depInfo);

		outputImg->MarkGpuModified();
		outputImg->shader_write_serial = outputImg->content_serial;

		// Invalidate both command buffer cached graphics state and scheduler DynamicState after external NGX calls.
		buffer.InvalidateGraphicsState();
		context.GetCommandScheduler().GetDynamicState().Invalidate();
		return DispatchOutcome::Handled;
	}

	return DispatchOutcome::NotHandled;
}

} // namespace Libs::Graphics::Dlss

#endif // KYTY_ENABLE_DLSS_NGX
