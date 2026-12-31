// SPDX-License-Identifier: GPL-2.0-only
// Autonomous C++20 parser for Ghost of Yotei AMD FSR3 cbFSR3Upscaler (0x90 bytes)
// -> NVIDIA DLSS Super Resolution evaluation parameters.
// GPL-2.0 clean: zero proprietary SDK headers, zero external dependencies.

#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <type_traits>

namespace Libs::Graphics::Dlss {

inline constexpr std::size_t kFsr3ConstantsSizeBytes = 0x90; // 144 bytes = 36 dwords

// Confirmed Ghost of Yotei FSR3 compute shader hashes (step1-fsr3-contract.md).
inline constexpr uint64_t kHashFsr3PrepassMask       = 0x7564766c31f39455ull; // Postprocessing>FSR3: NEVER skip (Bloom reads rw[0])
inline constexpr uint64_t kHashGenericClear          = 0x2bd3cd129405f9a9ull; // Generic fill/clear: NEVER skip by hash
inline constexpr uint64_t kHashFsr3PrepareInputs     = 0x5e221bbbc179b208ull; // Stage A: capture slots 0/1/3 + CB 0x90
inline constexpr uint64_t kHashFsr3PrepareReactivity = 0x614c27b278ad5cc6ull; // Stage B: safe to skip when DLSS frame active
inline constexpr uint64_t kHashFsr3LumaInstability   = 0xff50b1806a3c5b3eull; // Stage B: safe to skip when DLSS frame active
inline constexpr uint64_t kHashFsr3Accumulate        = 0xd243813a8f6fd98aull; // Stage C: replace with DLSS Evaluate -> slot 9

// Exact binary layout of Ghost of Yotei cbFSR3Upscaler (confirmed against 40 dumps + SPIR-V).
struct Fsr3RawConstants {
	int32_t  renderWidth;             // 0x00
	int32_t  renderHeight;            // 0x04
	int32_t  prevRenderWidth;         // 0x08
	int32_t  prevRenderHeight;        // 0x0C
	int32_t  upscaleWidth;            // 0x10
	int32_t  upscaleHeight;           // 0x14
	int32_t  prevUpscaleWidth;        // 0x18
	int32_t  prevUpscaleHeight;       // 0x1C
	int32_t  maxRenderWidth;          // 0x20
	int32_t  maxRenderHeight;         // 0x24
	int32_t  maxUpscaleWidth;         // 0x28
	int32_t  maxUpscaleHeight;        // 0x2C
	float    deviceToViewDepth[4];    // 0x30..0x3C: [0]~-1e-6, [1]~10.0, [2]=tanHalfFov, [3]=tanHalfFov*9/16
	float    jitterOffsetX;           // 0x40 (render-space pixels, [-0.5, +0.5])
	float    jitterOffsetY;           // 0x44 (render-space pixels, [-0.5, +0.5])
	float    prevJitterOffsetX;       // 0x48
	float    prevJitterOffsetY;       // 0x4C
	float    motionVectorScaleX;      // 0x50 (-1.0 in Yotei)
	float    motionVectorScaleY;      // 0x54 (-1.0 in Yotei)
	float    downscaleFactorX;        // 0x58 (renderW / upscaleW)
	float    downscaleFactorY;        // 0x5C (renderH / upscaleH)
	float    mvJitterCancellationX;   // 0x60 (0.0 in Yotei)
	float    mvJitterCancellationY;   // 0x64 (0.0 in Yotei)
	float    tanHalfFov;              // 0x68
	float    jitterSequenceLength;    // 0x6C (8, 18, 32, 72)
	float    deltaTimeSec;            // 0x70
	float    deltaPreExposure;        // 0x74
	float    viewSpaceToMetersFactor; // 0x78 (1.0)
	float    frameIndex;              // 0x7C (== 0.0f triggers FSR3 reset)
	float    velocityFactor;          // 0x80 (1.0)
	uint32_t reserved[3];             // 0x84..0x8C (0)
};

static_assert(sizeof(Fsr3RawConstants) == kFsr3ConstantsSizeBytes, "Fsr3RawConstants must be exactly 0x90 bytes");
static_assert(std::is_trivially_copyable_v<Fsr3RawConstants>, "Fsr3RawConstants must be trivially copyable");

enum class ParseError : uint32_t {
	None = 0,
	BufferTooSmall,
	NonFiniteFloat,
	InvalidDimensions,
	JitterOutOfRange,
	InvalidMotionVectorScale,
	InvalidDownscaleFactor,
	InvalidDepthParams,
	InvalidFovOrExposure,
	InvalidFrameIndex,
};

enum class DlssQualityPreset : uint32_t {
	UltraPerformance = 0,
	Performance      = 1,
	Balanced         = 2,
	Quality          = 3,
	DLAA             = 4,
};

enum ResetReason : uint32_t {
	ResetNone               = 0u,
	ResetFirstFrame         = 1u << 0,
	ResetFrameIndexZero     = 1u << 1, // Confirmed direct FSR3 reset (CB[0x7C] == 0.0f)
	ResetFrameIndexRewind   = 1u << 2,
	ResetFrameIndexGap      = 1u << 3,
	ResetUpscaleSizeChanged = 1u << 4,
	ResetFovJump            = 1u << 5,
	ResetExposureJump       = 1u << 6,
	ResetHandleRecreated    = 1u << 7,
};

struct DlssSignConfig {
	float mvSignX     = 1.0f; // +1.0f confirmed from SPIR-V (guest MV is UV current->prev)
	float mvSignY     = 1.0f;
	float jitterSignX = 1.0f;
	float jitterSignY = 1.0f;
};

struct DlssEvalParams {
	uint32_t          renderWidth      = 0;
	uint32_t          renderHeight     = 0;
	uint32_t          upscaleWidth     = 0;
	uint32_t          upscaleHeight    = 0;
	uint32_t          maxRenderWidth   = 0;
	uint32_t          maxRenderHeight  = 0;
	float             jitterOffsetX    = 0.0f; // Render-space pixels [-0.5, +0.5]
	float             jitterOffsetY    = 0.0f;
	float             mvecScaleX       = 0.0f; // Converts guest UV MV -> render-space pixel MV (current->prev)
	float             mvecScaleY       = 0.0f;
	float             deltaPreExposure = 1.0f;
	float             tanHalfFov       = 0.0f;
	float             frameIndex       = 0.0f;
	bool              depthInverted    = true;
	bool              mvLowRes         = true;
	bool              mvJittered       = false;
	bool              isHdr            = true;
	bool              reset            = false;
	uint32_t          resetReasons     = ResetNone;
	DlssQualityPreset autoQuality      = DlssQualityPreset::Quality;
};

struct ParseResult {
	bool             ok    = false;
	ParseError       error = ParseError::None;
	Fsr3RawConstants raw {};
	DlssEvalParams   dlss {};
};

inline bool IsFinite(float v) noexcept {
	return std::isfinite(v);
}

inline DlssQualityPreset SelectAutoQuality(float downscaleX, float downscaleY) noexcept {
	const float ratio = 0.5f * (downscaleX + downscaleY);
	if (ratio >= 0.95f) return DlssQualityPreset::DLAA;
	if (ratio >= 0.62f) return DlssQualityPreset::Quality;
	if (ratio >= 0.55f) return DlssQualityPreset::Balanced;
	if (ratio >= 0.45f) return DlssQualityPreset::Performance;
	return DlssQualityPreset::UltraPerformance;
}

inline ParseResult ParseFsr3Constants(std::span<const uint8_t> bytes,
                                      const DlssSignConfig&    signs = {}) noexcept {
	ParseResult res {};
	if (bytes.size() < kFsr3ConstantsSizeBytes) {
		res.error = ParseError::BufferTooSmall;
		return res;
	}

	std::memcpy(&res.raw, bytes.data(), kFsr3ConstantsSizeBytes);
	const Fsr3RawConstants& c = res.raw;

	// 1. Validate all float fields for NaN/Inf.
	const float floats[] = {
	    c.deviceToViewDepth[0], c.deviceToViewDepth[1], c.deviceToViewDepth[2], c.deviceToViewDepth[3],
	    c.jitterOffsetX, c.jitterOffsetY, c.prevJitterOffsetX, c.prevJitterOffsetY,
	    c.motionVectorScaleX, c.motionVectorScaleY,
	    c.downscaleFactorX, c.downscaleFactorY,
	    c.mvJitterCancellationX, c.mvJitterCancellationY,
	    c.tanHalfFov, c.jitterSequenceLength, c.deltaTimeSec,
	    c.deltaPreExposure, c.viewSpaceToMetersFactor, c.frameIndex, c.velocityFactor,
	};
	for (float f : floats) {
		if (!IsFinite(f)) {
			res.error = ParseError::NonFiniteFloat;
			return res;
		}
	}

	// 2. Validate dimensions.
	constexpr int32_t kMinDim = 64;
	constexpr int32_t kMaxDim = 16384;
	auto validDim = [](int32_t w, int32_t h) noexcept {
		return w >= kMinDim && w <= kMaxDim && h >= kMinDim && h <= kMaxDim;
	};
	if (!validDim(c.renderWidth, c.renderHeight) ||
	    !validDim(c.upscaleWidth, c.upscaleHeight) ||
	    !validDim(c.maxRenderWidth, c.maxRenderHeight) ||
	    !validDim(c.maxUpscaleWidth, c.maxUpscaleHeight) ||
	    c.renderWidth > c.upscaleWidth ||
	    c.renderHeight > c.upscaleHeight ||
	    c.renderWidth > c.maxRenderWidth ||
	    c.renderHeight > c.maxRenderHeight) {
		res.error = ParseError::InvalidDimensions;
		return res;
	}

	// 3. Validate jitter range (render-space pixels in [-0.5, +0.5]).
	constexpr float kJitterLimit = 0.5005f;
	if (std::fabs(c.jitterOffsetX) > kJitterLimit || std::fabs(c.jitterOffsetY) > kJitterLimit ||
	    std::fabs(c.prevJitterOffsetX) > kJitterLimit || std::fabs(c.prevJitterOffsetY) > kJitterLimit) {
		res.error = ParseError::JitterOutOfRange;
		return res;
	}

	// 4. Validate MV scale (non-zero, reasonable magnitude).
	if (std::fabs(c.motionVectorScaleX) < 1e-4f || std::fabs(c.motionVectorScaleY) < 1e-4f) {
		res.error = ParseError::InvalidMotionVectorScale;
		return res;
	}

	// 5. Validate downscale factor matches render / upscale.
	const float expectedScaleX = static_cast<float>(c.renderWidth) / static_cast<float>(c.upscaleWidth);
	const float expectedScaleY = static_cast<float>(c.renderHeight) / static_cast<float>(c.upscaleHeight);
	if (std::fabs(c.downscaleFactorX - expectedScaleX) > 0.01f ||
	    std::fabs(c.downscaleFactorY - expectedScaleY) > 0.01f) {
		res.error = ParseError::InvalidDownscaleFactor;
		return res;
	}

	// 6. Validate depth conversion coefficients (z_view = c1 * v2m / (depth - c0)).
	if (std::fabs(c.deviceToViewDepth[1]) < 1e-6f || c.viewSpaceToMetersFactor <= 0.0f) {
		res.error = ParseError::InvalidDepthParams;
		return res;
	}

	// 7. Validate FOV, jitter sequence length, deltaTime, deltaPreExposure.
	if (c.tanHalfFov <= 0.01f || c.tanHalfFov > 10.0f ||
	    c.jitterSequenceLength < 1.0f || c.deltaPreExposure <= 0.0f || c.deltaTimeSec < 0.0f) {
		res.error = ParseError::InvalidFovOrExposure;
		return res;
	}

	// 8. Validate frame index.
	if (c.frameIndex < 0.0f) {
		res.error = ParseError::InvalidFrameIndex;
		return res;
	}

	// Populate DLSS evaluation parameters.
	DlssEvalParams& d = res.dlss;
	d.renderWidth      = static_cast<uint32_t>(c.renderWidth);
	d.renderHeight     = static_cast<uint32_t>(c.renderHeight);
	d.upscaleWidth     = static_cast<uint32_t>(c.upscaleWidth);
	d.upscaleHeight    = static_cast<uint32_t>(c.upscaleHeight);
	d.maxRenderWidth   = static_cast<uint32_t>(c.maxRenderWidth);
	d.maxRenderHeight  = static_cast<uint32_t>(c.maxRenderHeight);
	d.jitterOffsetX    = c.jitterOffsetX * signs.jitterSignX;
	d.jitterOffsetY    = c.jitterOffsetY * signs.jitterSignY;

	// SPIR-V confirmed:
	//   PREPARE-INPUTS: mv_fsr = motionVectorScale * mv_guest  (with motionVectorScale = (-1, -1))
	//   ACCUMULATE:     uv_prev = uv_curr - mv_fsr = uv_curr + (-motionVectorScale) * mv_guest
	// DLSS expects pixel delta in render-space (current -> prev):
	//   px_prev = px_curr + mv_guest * mvecScale
	d.mvecScaleX       = static_cast<float>(c.renderWidth)  * (-c.motionVectorScaleX) * signs.mvSignX;
	d.mvecScaleY       = static_cast<float>(c.renderHeight) * (-c.motionVectorScaleY) * signs.mvSignY;

	d.deltaPreExposure = c.deltaPreExposure;
	d.tanHalfFov       = c.tanHalfFov;
	d.frameIndex       = c.frameIndex;
	d.depthInverted    = (c.deviceToViewDepth[1] > 0.0f && c.deviceToViewDepth[0] <= 0.0f);
	d.mvLowRes         = true;
	d.mvJittered       = (std::fabs(c.mvJitterCancellationX) > 1e-6f || std::fabs(c.mvJitterCancellationY) > 1e-6f);
	d.isHdr            = true;
	d.autoQuality      = SelectAutoQuality(c.downscaleFactorX, c.downscaleFactorY);
	if (c.frameIndex == 0.0f) {
		d.reset        = true;
		d.resetReasons = ResetFrameIndexZero;
	}

	res.ok = true;
	return res;
}

class DlssFsr3Tracker {
public:
	void ResetState() noexcept {
		m_hasPrev = false;
		m_prev    = {};
	}

	ParseResult Update(std::span<const uint8_t> bytes,
	                   const DlssSignConfig&    signs = {}) noexcept {
		ParseResult res = ParseFsr3Constants(bytes, signs);
		if (!res.ok) {
			return res;
		}

		uint32_t reasons = res.dlss.resetReasons;
		if (!m_hasPrev) {
			reasons |= ResetFirstFrame;
		} else {
			if (res.raw.frameIndex <= m_prev.frameIndex) {
				reasons |= ResetFrameIndexRewind;
			} else if ((res.raw.frameIndex - m_prev.frameIndex) > 1.5f) {
				reasons |= ResetFrameIndexGap;
			}
			if (res.raw.upscaleWidth != m_prev.upscaleWidth ||
			    res.raw.upscaleHeight != m_prev.upscaleHeight) {
				reasons |= ResetUpscaleSizeChanged;
			}
			if (std::fabs(res.raw.tanHalfFov - m_prev.tanHalfFov) > 0.15f) {
				reasons |= ResetFovJump;
			}
			if (res.raw.deltaPreExposure < 0.25f || res.raw.deltaPreExposure > 4.0f) {
				reasons |= ResetExposureJump;
			}
		}

		res.dlss.resetReasons = reasons;
		res.dlss.reset        = (reasons != ResetNone);
		m_prev                = res.raw;
		m_hasPrev             = true;
		return res;
	}

private:
	bool             m_hasPrev = false;
	Fsr3RawConstants m_prev {};
};

} // namespace Libs::Graphics::Dlss
