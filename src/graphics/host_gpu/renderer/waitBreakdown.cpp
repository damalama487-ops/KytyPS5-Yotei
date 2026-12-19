#include "graphics/host_gpu/renderer/waitBreakdown.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>

namespace Libs::Graphics::WaitBreakdown {

namespace {

constexpr size_t kSiteCount = static_cast<size_t>(Site::Count);
constexpr std::array<const char*, kSiteCount> kSiteNames = {
    "Other",
    "HiZ_ServeImageRead",
    "ReadMemory_Sync",
    "ReadMemory_Eager",
    "WaitDirectGpuWrites",
    "StreamWrap",
    "Unmap",
    "Swapchain",
    "UploadSync",
};

constexpr int64_t kReportIntervalNs = 5'000'000'000LL;

thread_local Site t_current_site = Site::Other;

std::array<std::array<std::atomic<uint64_t>, kSiteCount>, 2> g_calls {};
std::array<std::array<std::atomic<uint64_t>, kSiteCount>, 2> g_nanos {};
std::array<std::array<std::atomic<uint64_t>, kSiteCount>, 2> g_max_ns {};
std::atomic<int64_t>                                         g_next_report_ns {0};

int64_t NowNs() noexcept {
	return std::chrono::duration_cast<std::chrono::nanoseconds>(
	           std::chrono::steady_clock::now().time_since_epoch())
	    .count();
}

void UpdateMax(std::atomic<uint64_t>& target, uint64_t value) noexcept {
	uint64_t cur = target.load(std::memory_order_relaxed);
	while (value > cur && !target.compare_exchange_weak(cur, value, std::memory_order_relaxed)) {
	}
}

void ReportBucket(size_t bucket, const char* label) noexcept {
	std::array<uint64_t, kSiteCount> calls {};
	std::array<uint64_t, kSiteCount> nanos {};
	std::array<uint64_t, kSiteCount> max_ns {};
	uint64_t                         total_calls = 0;
	uint64_t                         total_nanos = 0;
	for (size_t i = 0; i < kSiteCount; ++i) {
		calls[i]  = g_calls[bucket][i].exchange(0, std::memory_order_relaxed);
		nanos[i]  = g_nanos[bucket][i].exchange(0, std::memory_order_relaxed);
		max_ns[i] = g_max_ns[bucket][i].exchange(0, std::memory_order_relaxed);
		total_calls += calls[i];
		total_nanos += nanos[i];
	}
	if (total_calls == 0) return;
	char line[1024];
	int  pos = std::snprintf(line, sizeof(line),
	                         "PERF_WAIT_BREAKDOWN thread=%s total_ms=%.2f calls=%llu sites=[",
	                         label, static_cast<double>(total_nanos) / 1e6,
	                         static_cast<unsigned long long>(total_calls));
	bool first = true;
	for (size_t i = 0; i < kSiteCount && pos > 0 && static_cast<size_t>(pos) < sizeof(line) - 16; ++i) {
		if (calls[i] == 0) continue;
		const int wrote = std::snprintf(line + pos, sizeof(line) - static_cast<size_t>(pos),
		                                "%s%s=%.2f/%llu/%.2f", first ? "" : " ", kSiteNames[i],
		                                static_cast<double>(nanos[i]) / 1e6,
		                                static_cast<unsigned long long>(calls[i]),
		                                static_cast<double>(max_ns[i]) / 1e6);
		if (wrote <= 0) break;
		pos += wrote;
		first = false;
	}
	if (pos > 0 && static_cast<size_t>(pos) < sizeof(line) - 3) {
		line[pos++] = ']';
		line[pos++] = '\n';
		line[pos]   = '\0';
		std::fputs(line, stderr);
	}
}

void MaybeReport() noexcept {
	const int64_t now  = NowNs();
	int64_t       next = g_next_report_ns.load(std::memory_order_relaxed);
	if (next == 0) {
		int64_t expected = 0;
		(void)g_next_report_ns.compare_exchange_strong(expected, now + kReportIntervalNs, std::memory_order_relaxed);
		return;
	}
	if (now < next) return;
	if (!g_next_report_ns.compare_exchange_strong(next, now + kReportIntervalNs, std::memory_order_relaxed)) {
		return;
	}
	ReportBucket(0, "gpu_exec");
	ReportBucket(1, "other");
}

} // namespace

bool Enabled() noexcept {
	static const bool enabled = [] {
		const char* v = std::getenv("KYTY_DIAG_WAIT_BREAKDOWN");
		return v != nullptr && v[0] == '1' && v[1] == '\0';
	}();
	return enabled;
}

Site CurrentSite() noexcept {
	return t_current_site;
}

Site SetCurrentSite(Site site) noexcept {
	const Site prev = t_current_site;
	t_current_site  = site;
	return prev;
}

void RecordWait(uint64_t nanos, bool is_gpu_thread) noexcept {
	if (!Enabled()) return;
	const size_t bucket = is_gpu_thread ? 0u : 1u;
	size_t       site   = static_cast<size_t>(t_current_site);
	if (site >= kSiteCount) site = 0u;
	g_calls[bucket][site].fetch_add(1, std::memory_order_relaxed);
	g_nanos[bucket][site].fetch_add(nanos, std::memory_order_relaxed);
	UpdateMax(g_max_ns[bucket][site], nanos);
	MaybeReport();
}

} // namespace Libs::Graphics::WaitBreakdown
