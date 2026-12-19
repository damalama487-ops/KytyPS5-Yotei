#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_WAITBREAKDOWN_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_WAITBREAKDOWN_H_

#include <cstdint>

namespace Libs::Graphics::WaitBreakdown {

enum class Site : uint8_t {
	Other = 0,
	HiZ_ServeImageRead,
	ReadMemory_Sync,
	ReadMemory_Eager,
	WaitDirectGpuWrites,
	StreamWrap,
	Unmap,
	Swapchain,
	UploadSync,
	Count
};

[[nodiscard]] bool Enabled() noexcept;
[[nodiscard]] Site CurrentSite() noexcept;
Site               SetCurrentSite(Site site) noexcept;
void               RecordWait(uint64_t nanos, bool is_gpu_thread) noexcept;

class Scope {
public:
	explicit Scope(Site site, bool preserve_existing = false) noexcept : m_active(Enabled()) {
		if (!m_active) return;
		const Site prev = CurrentSite();
		if (preserve_existing && prev != Site::Other) {
			m_active = false;
			return;
		}
		m_prev = SetCurrentSite(site);
	}
	~Scope() noexcept {
		if (m_active) {
			(void)SetCurrentSite(m_prev);
		}
	}
	Scope(const Scope&)            = delete;
	Scope& operator=(const Scope&) = delete;

private:
	bool m_active = false;
	Site m_prev   = Site::Other;
};

} // namespace Libs::Graphics::WaitBreakdown

#endif /* EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_WAITBREAKDOWN_H_ */
