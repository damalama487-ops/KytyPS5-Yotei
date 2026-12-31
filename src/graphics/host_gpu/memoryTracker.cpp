#include "graphics/host_gpu/memoryTracker.h"

#include "common/cpuPack2Flags.h"

#include "common/alignment.h"
#include "common/assert.h"
#include "graphics/host_gpu/renderer/debugSample.h"

#include <algorithm>
#include <vector>


namespace Libs::Graphics {

static_assert(std::atomic<void*>::is_always_lock_free);

MemoryTracker::MemoryTracker(PageManager& page_manager): m_page_manager(page_manager) {
	m_regions = std::make_unique<std::atomic<RegionManager*>[]>(REGION_COUNT);
}

MemoryTracker::~MemoryTracker() = default;

#if KYTY_BUILD == KYTY_BUILD_DEBUG
void MemoryTracker::ValidateGpuDirtyPages(const RangeSet& dirty, uint64_t vaddr, uint64_t size,
                                          const char* operation) const noexcept {
	if (!GuestRange {vaddr, size}.Valid() || (vaddr & (TRACKER_PAGE_SIZE - 1)) != 0 ||
	    (size & (TRACKER_PAGE_SIZE - 1)) != 0) {
		EXIT("MemoryTracker: invalid dirty-page validation range\n");
	}
	for (auto page = vaddr; page < vaddr + size; page += TRACKER_PAGE_SIZE) {
		if (!dirty.Intersects(page, TRACKER_PAGE_SIZE)) {
			EXIT("MemoryTracker: GPU-dirty tracker page has no dirty bytes, operation=%s "
			     "addr=0x%016" PRIx64 "\n",
			     operation, page);
		}
	}
}

void MemoryTracker::ValidateGpuDirtyOwnership(const RangeSet& dirty, uint64_t vaddr, uint64_t size,
                                              const char* operation) {
	ValidateRange(vaddr, size);
	const auto begin = Common::AlignDown(vaddr, TRACKER_PAGE_SIZE);
	const auto end   = Common::AlignUp(vaddr + size, TRACKER_PAGE_SIZE);
	for (auto page = begin; page < end; page += TRACKER_PAGE_SIZE) {
		const bool has_dirty_bytes = dirty.Intersects(page, TRACKER_PAGE_SIZE);
		if (IsRegionGpuModified(page, TRACKER_PAGE_SIZE) != has_dirty_bytes) {
			EXIT("MemoryTracker: tracker and byte ownership disagree, operation=%s "
			     "addr=0x%016" PRIx64 "\n",
			     operation, page);
		}
	}
}
#endif

void MemoryTracker::ValidateRange(uint64_t vaddr, uint64_t size) {
	if (!GuestRange {vaddr, size}.Valid()) {
		EXIT("invalid memory tracker range\n");
	}
}

RegionManager* MemoryTracker::GetOrCreateRegion(uint64_t index) {
	if (auto* manager = m_regions[index].load(std::memory_order_acquire); manager != nullptr) {
		return manager;
	}
	std::lock_guard lock(m_region_mutex);
	if (auto* manager = m_regions[index].load(std::memory_order_acquire); manager != nullptr) {
		return manager;
	}
	auto  manager = std::make_unique<RegionManager>(m_page_manager, index * TRACKER_REGION_SIZE);
	auto* ptr     = manager.get();
	m_region_storage.push_back(std::move(manager));
	m_regions[index].store(ptr, std::memory_order_release);
	return ptr;
}

void MemoryTracker::QueueBdaSync(uint64_t vaddr, uint64_t size) {
	const auto begin = Common::AlignDown(vaddr, TRACKER_PAGE_SIZE);
	const auto end   = Common::AlignUp(vaddr + size, TRACKER_PAGE_SIZE);
	std::lock_guard lock(m_bda_sync_mutex);
	m_bda_sync.Add(begin, end - begin);
}

RangeSet MemoryTracker::TakeBdaSync() {
	std::lock_guard lock(m_bda_sync_mutex);
	return std::exchange(m_bda_sync, RangeSet {});
}

bool MemoryTracker::IsRegionCpuModified(uint64_t vaddr, uint64_t size) {
	CheckNotInUploadCallback();
	return Iterate<true>(vaddr, size, [](RegionManager* manager, uint64_t offset, uint64_t bytes) {
		if (!manager->MaybeModified<DirtySource::Cpu>()) {
			return false;
		}
		std::scoped_lock lock(manager->lock);
		return manager->IsModified<DirtySource::Cpu>(offset, bytes);
	});
}

bool MemoryTracker::IsRegionGpuModified(uint64_t vaddr, uint64_t size) {
	CheckNotInUploadCallback();
	return Iterate<false>(vaddr, size, [](RegionManager* manager, uint64_t offset, uint64_t bytes) {
		if (!manager->MaybeModified<DirtySource::Gpu>()) {
			return false;
		}
		std::scoped_lock lock(manager->lock);
		return manager->IsModified<DirtySource::Gpu>(offset, bytes);
	});
}

void MemoryTracker::MarkRegionAsCpuModified(uint64_t vaddr, uint64_t size) {
	CheckNotInUploadCallback();
	Iterate<true>(vaddr, size, [](RegionManager* manager, uint64_t offset, uint64_t bytes) {
		std::scoped_lock lock(manager->lock);
		manager->ChangeState<DirtySource::Cpu, true>(manager->GetCpuAddr() + offset, bytes);
	});
}

void MemoryTracker::MarkRegionAsGpuModified(uint64_t vaddr, uint64_t size) {
	CheckNotInUploadCallback();
	Iterate<true>(vaddr, size, [](RegionManager* manager, uint64_t offset, uint64_t bytes) {
		std::scoped_lock lock(manager->lock);
		manager->ChangeState<DirtySource::Gpu, true>(manager->GetCpuAddr() + offset, bytes);
	});
	if (s_census_hook != nullptr) {
		s_census_hook(vaddr, size, CensusMark, reinterpret_cast<uint64_t>(__builtin_return_address(0)));
	}
}

void MemoryTracker::UnmarkRegionAsGpuModified(uint64_t vaddr, uint64_t size) {
	CheckNotInUploadCallback();
	const bool t5_batch = Common::CpuPack2::T5ProtectBatch();
	Iterate<false>(vaddr, size, [t5_batch](RegionManager* manager, uint64_t offset, uint64_t bytes) {
		if (t5_batch && !manager->MaybeModified<DirtySource::Gpu>()) return;
		std::scoped_lock lock(manager->lock);
		manager->ChangeState<DirtySource::Gpu, false>(manager->GetCpuAddr() + offset, bytes);
	});
	if (s_census_hook != nullptr) {
		s_census_hook(vaddr, size, CensusUnmark, reinterpret_cast<uint64_t>(__builtin_return_address(0)));
	}
}

bool MemoryTracker::ReleaseGpuToCpu(uint64_t vaddr, uint64_t size) {
	CheckNotInUploadCallback();
	bool merged = true;
	// As MarkRegionAsCpuModified: a missing region is created (UnmarkRegionAsGpuModified would skip it; it holds no
	// GPU-modified page, so its unmark changes nothing).
	Iterate<true>(vaddr, size, [&](RegionManager* manager, uint64_t offset, uint64_t bytes) {
		std::scoped_lock lock(manager->lock);
		if (!manager->ReleaseGpuToCpu(manager->GetCpuAddr() + offset, bytes)) {
			merged = false;
		}
	});
	if (s_census_hook != nullptr) {
		s_census_hook(vaddr, size, CensusRelease, reinterpret_cast<uint64_t>(__builtin_return_address(0)));
	}
	return merged;
}

bool MemoryTracker::ReleaseWindowGpuToCpu(uint64_t unmark_lo, uint64_t unmark_hi, uint64_t cpu_vaddr,
                                          uint64_t cpu_size) {
	CheckNotInUploadCallback();
	if (unmark_lo >= unmark_hi) return ReleaseGpuToCpu(cpu_vaddr, cpu_size);
	ValidateRange(unmark_lo, unmark_hi - unmark_lo);
	ValidateRange(cpu_vaddr, cpu_size);
	const uint64_t cpu_hi    = cpu_vaddr + cpu_size;
	const uint64_t first_idx = unmark_lo / TRACKER_REGION_SIZE;
	const uint64_t last_idx  = (unmark_hi - 1u) / TRACKER_REGION_SIZE;
	bool           merged    = true;
	for (uint64_t idx = first_idx; idx <= last_idx; ++idx) {
		const uint64_t reg_base = idx * TRACKER_REGION_SIZE;
		const uint64_t reg_end  = reg_base + TRACKER_REGION_SIZE;
		const uint64_t u_lo     = std::max(reg_base, unmark_lo);
		const uint64_t u_hi     = std::min(reg_end, unmark_hi);
		const uint64_t c_lo     = std::max(reg_base, cpu_vaddr);
		const uint64_t c_hi     = std::min(reg_end, cpu_hi);
		const bool     has_cpu  = c_lo < c_hi;
		auto*          manager  = m_regions[idx].load(std::memory_order_acquire);
		if (manager == nullptr) {
			if (!has_cpu) continue;
			manager = GetOrCreateRegion(idx);
		}
		if (has_cpu) {
			std::scoped_lock lock(manager->lock);
			if (!manager->ReleaseWindowGpuToCpu(u_lo, u_hi - u_lo, c_lo, c_hi - c_lo)) {
				merged = false;
			}
		} else {
			if (!manager->MaybeModified<DirtySource::Gpu>()) continue;
			std::scoped_lock lock(manager->lock);
			manager->ChangeState<DirtySource::Gpu, false>(u_lo, u_hi - u_lo);
		}
	}
	if (s_census_hook != nullptr) {
		const uint64_t page_lo = std::max(unmark_lo, cpu_vaddr & ~(TRACKER_PAGE_SIZE - 1u));
		const uint64_t page_hi = std::min(unmark_hi, (cpu_hi + TRACKER_PAGE_SIZE - 1u) & ~(TRACKER_PAGE_SIZE - 1u));
		const auto     ret     = reinterpret_cast<uint64_t>(__builtin_return_address(0));
		if (unmark_lo < page_lo) s_census_hook(unmark_lo, page_lo - unmark_lo, CensusUnmark, ret);
		if (page_hi < unmark_hi) s_census_hook(page_hi, unmark_hi - page_hi, CensusUnmark, ret);
		s_census_hook(cpu_vaddr, cpu_size, CensusRelease, ret);
	}
	return merged;
}

void MemoryTracker::UntrackMemory(uint64_t vaddr, uint64_t size) {
	CheckNotInUploadCallback();
	NoteGpuCleanRange(vaddr, size); // the write memo
	std::vector<RegionManager*> managers;
	managers.reserve((vaddr % TRACKER_REGION_SIZE + size + TRACKER_REGION_SIZE - 1) /
	                 TRACKER_REGION_SIZE);
	Iterate<false>(vaddr, size, [&](RegionManager* manager, uint64_t, uint64_t) {
		managers.push_back(manager);
	});

	std::vector<std::unique_lock<TrackingSpinLock>> locks;
	locks.reserve(managers.size());
	for (auto* manager: managers) {
		locks.emplace_back(manager->lock);
	}
	if (Iterate<false>(vaddr, size, [](RegionManager* manager, uint64_t offset, uint64_t bytes) {
		    return manager->IsModified<DirtySource::Gpu>(offset, bytes);
	    })) {
		EXIT("cannot untrack GPU-dirty memory\n");
	}
	Iterate<false>(vaddr, size, [](RegionManager* manager, uint64_t offset, uint64_t bytes) {
		manager->ChangeState<DirtySource::Cpu, true>(manager->GetCpuAddr() + offset, bytes);
	});
}

uint32_t MemoryTracker::CommitDeferredProtections(std::vector<RegionManager*>& pending) {
	CheckNotInUploadCallback();
	if (pending.empty()) {
		return 0;
	}
	std::sort(pending.begin(), pending.end(),
	          [](const RegionManager* a, const RegionManager* b) { return a->GetCpuAddr() < b->GetCpuAddr(); });
	uint32_t updated = 0;
	for (auto* manager: pending) {
		std::scoped_lock lock(manager->lock);
		if (manager->CommitDeferredProtection()) {
			updated++;
		}
	}
	pending.clear();
	return updated;
}

} // namespace Libs::Graphics
