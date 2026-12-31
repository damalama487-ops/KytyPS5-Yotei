#ifndef KYTY_SPIRV_VMM_L1_REWRITE_H_
#define KYTY_SPIRV_VMM_L1_REWRITE_H_

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

// Post-pass that switches a compiled SPIR-V module from GLSL450 Coherent/Volatile
// buffers to SPV_KHR_vulkan_memory_model per-access visibility (KYTY_PERF_VMM_L1_CACHE):
//   - Drops OpDecorate/OpMemberDecorate Coherent on StorageBuffer/PhysicalStorageBuffer
//     (keeps Workgroup storage class untouched).
//   - Determines every pointer operand's StorageClass via O(1) id_type -> ptr_type_sc.
//   - On OpLoad (StorageBuffer / PhysicalStorageBuffer):
//       * preserves Aligned (0x2) + its literal FIRST before any scope ID operands;
//       * drops Volatile (0x1);
//       * non-volatile (plain) loads get NonPrivatePointer (0x20) only -> L1-cached!
//       * volatile (GLC/DLC) loads get NonPrivatePointer | MakePointerVisible (0x30) +
//         (workgroup_load_relax ? wg_scope_id : dev_scope_id).
//   - On OpStore (StorageBuffer / PhysicalStorageBuffer):
//       * preserves Aligned (0x2) + its literal FIRST before any scope ID operands;
//       * drops Volatile (0x1);
//       * adds NonPrivatePointer | MakePointerAvailable (0x28) + dev_scope_id.
//
// Zero external dependencies so it can be unit-tested standalone offline on real .spv dumps.
namespace Libs::Graphics::ShaderRecompiler::Spirv::VmmL1 {

inline constexpr uint16_t kOpDecorate         = 71u;
inline constexpr uint16_t kOpMemberDecorate   = 72u;
inline constexpr uint16_t kOpTypePointer      = 32u;
inline constexpr uint16_t kOpLoad             = 61u;
inline constexpr uint16_t kOpStore            = 62u;

inline constexpr uint32_t kDecCoherent        = 23u;

inline constexpr uint32_t kScWorkgroup             = 4u;
inline constexpr uint32_t kScStorageBuffer         = 12u;
inline constexpr uint32_t kScPhysicalStorageBuffer = 5349u;

inline constexpr uint32_t kMemVolatile             = 0x01u;
inline constexpr uint32_t kMemAligned              = 0x02u;
inline constexpr uint32_t kMemNontemporal          = 0x04u;
inline constexpr uint32_t kMemMakePointerAvailable = 0x08u;
inline constexpr uint32_t kMemMakePointerVisible   = 0x10u;
inline constexpr uint32_t kMemNonPrivatePointer    = 0x20u;

struct RewriteStats {
	uint32_t dropped_coherent       = 0;
	uint32_t plain_loads_l1         = 0;
	uint32_t volatile_loads_wg      = 0;
	uint32_t volatile_loads_dev     = 0;
	uint32_t stores_dev             = 0;
	uint32_t aligned_preserved      = 0;
};

inline bool IsPtrTypeWithResult(uint16_t op, uint32_t wc) {
	// Most instructions that produce a pointer result follow SPIR-V convention:
	// word[1] = Result Type ID, word[2] = Result ID.
	// Explicit exclusion of opcodes that have no Result Type or put Result ID first.
	switch (op) {
		case 5:  // OpName
		case 6:  // OpMemberName
		case 7:  // OpString
		case 8:  // OpLine
		case 10: // OpExtension
		case 11: // OpExtInstImport
		case 14: // OpMemoryModel
		case 15: // OpEntryPoint
		case 16: // OpExecutionMode
		case 17: // OpCapability
		case 19: // OpTypeVoid
		case 20: // OpTypeBool
		case 21: // OpTypeInt
		case 22: // OpTypeFloat
		case 23: // OpTypeVector
		case 24: // OpTypeMatrix
		case 25: // OpTypeImage
		case 26: // OpTypeSampler
		case 27: // OpTypeSampledImage
		case 28: // OpTypeArray
		case 29: // OpTypeRuntimeArray
		case 30: // OpTypeStruct
		case 31: // OpTypeOpaque
		case 32: // OpTypePointer
		case 33: // OpTypeFunction
		case 54: // OpFunction (handled cleanly because Result Type is fn return, not ptr)
		case 56: // OpFunctionEnd
		case 62: // OpStore
		case 71: // OpDecorate
		case 72: // OpMemberDecorate
		case 73: // OpDecorationGroup
		case 74: // OpGroupDecorate
		case 75: // OpGroupMemberDecorate
		case 224: // OpControlBarrier
		case 225: // OpMemoryBarrier
		case 247: // OpLoopMerge
		case 246: // OpSelectionMerge
		case 248: // OpLabel
		case 249: // OpBranch
		case 250: // OpBranchConditional
		case 251: // OpSwitch
		case 252: // OpKill
		case 253: // OpReturn
		case 254: // OpReturnValue
		case 255: // OpUnreachable
		case 317: // OpNoLine
			return false;
		default:
			return wc >= 3u;
	}
}

inline std::vector<uint32_t> RewriteModule(const std::vector<uint32_t>& module,
                                           uint32_t wg_scope_id, uint32_t dev_scope_id,
                                           bool workgroup_load_relax,
                                           RewriteStats* out_stats = nullptr) {
	RewriteStats stats {};
	if (module.size() < 5u || module[0] != 0x07230203u) {
		if (out_stats != nullptr) *out_stats = stats;
		return module;
	}

	// Pass 1: collect pointer types and map every result_id whose type is a StorageBuffer or
	// PhysicalStorageBuffer pointer directly to its StorageClass.
	std::unordered_map<uint32_t, uint32_t> ptr_type_sc;
	std::unordered_map<uint32_t, uint32_t> id_sc;
	for (size_t at = 5u; at < module.size();) {
		const uint32_t wc = module[at] >> 16u;
		const uint16_t op = static_cast<uint16_t>(module[at] & 0xffffu);
		if (wc == 0u || at + wc > module.size()) break;
		if (op == kOpTypePointer && wc >= 4u) {
			const uint32_t sc = module[at + 2u];
			if (sc == kScStorageBuffer || sc == kScPhysicalStorageBuffer || sc == kScWorkgroup) {
				ptr_type_sc[module[at + 1u]] = sc;
			}
		} else if (IsPtrTypeWithResult(op, wc)) {
			const auto it = ptr_type_sc.find(module[at + 1u]);
			if (it != ptr_type_sc.end()) {
				id_sc[module[at + 2u]] = it->second;
			}
		}
		at += wc;
	}

	// Pass 2: rewrite Coherent decorations and OpLoad/OpStore memory operands.
	std::vector<uint32_t> result;
	result.reserve(module.size() + module.size() / 16u);
	result.insert(result.end(), module.begin(), module.begin() + 5);

	auto emit_mem_operands = [&](const uint32_t* words, uint32_t count, uint32_t mask_word,
	                             bool is_load, bool is_volatile, uint32_t sc) {
		uint32_t old_mask = count > mask_word ? words[mask_word] : 0u;
		uint32_t align_val = 0u;
		bool     has_align = false;
		if (count > mask_word) {
			size_t cur = mask_word + 1u;
			if ((old_mask & kMemAligned) != 0u && cur < count) {
				has_align = true;
				align_val = words[cur++];
				++stats.aligned_preserved;
			}
		}
		uint32_t new_mask = (old_mask & kMemNontemporal);
		if (has_align) new_mask |= kMemAligned;
		new_mask |= kMemNonPrivatePointer;
		uint32_t scope_id = 0u;
		if (is_load) {
			if (is_volatile) {
				new_mask |= kMemMakePointerVisible;
				scope_id = workgroup_load_relax ? wg_scope_id : dev_scope_id;
				if (workgroup_load_relax) ++stats.volatile_loads_wg;
				else ++stats.volatile_loads_dev;
			} else {
				++stats.plain_loads_l1;
			}
		} else {
			new_mask |= kMemMakePointerAvailable;
			scope_id = dev_scope_id;
			++stats.stores_dev;
		}
		(void)sc;
		const size_t start = result.size();
		result.insert(result.end(), words, words + mask_word);
		result.push_back(new_mask);
		if (has_align) result.push_back(align_val);
		if (scope_id != 0u) result.push_back(scope_id);
		const uint32_t new_wc = static_cast<uint32_t>(result.size() - start);
		result[start] = (new_wc << 16u) | (words[0] & 0xffffu);
	};

	for (size_t at = 5u; at < module.size();) {
		const uint32_t wc = module[at] >> 16u;
		const uint16_t op = static_cast<uint16_t>(module[at] & 0xffffu);
		if (wc == 0u || at + wc > module.size()) break;
		const uint32_t* words = &module[at];
		const bool is_coh_dec = (op == kOpDecorate && wc >= 3u && words[2] == kDecCoherent) ||
		                        (op == kOpMemberDecorate && wc >= 4u && words[3] == kDecCoherent);
		if (is_coh_dec) {
			++stats.dropped_coherent;
			at += wc;
			continue;
		}
		if (op == kOpLoad && wc >= 4u) {
			const auto it = id_sc.find(words[3]);
			if (it != id_sc.end() &&
			    (it->second == kScStorageBuffer || it->second == kScPhysicalStorageBuffer)) {
				const uint32_t old_mask    = wc > 4u ? words[4] : 0u;
				const bool     is_volatile = (old_mask & kMemVolatile) != 0u;
				emit_mem_operands(words, wc, 4u, /*is_load=*/true, is_volatile, it->second);
				at += wc;
				continue;
			}
		} else if (op == kOpStore && wc >= 3u) {
			const auto it = id_sc.find(words[1]);
			if (it != id_sc.end() &&
			    (it->second == kScStorageBuffer || it->second == kScPhysicalStorageBuffer)) {
				const uint32_t old_mask    = wc > 3u ? words[3] : 0u;
				const bool     is_volatile = (old_mask & kMemVolatile) != 0u;
				emit_mem_operands(words, wc, 3u, /*is_load=*/false, is_volatile, it->second);
				at += wc;
				continue;
			}
		}
		result.insert(result.end(), words, words + wc);
		at += wc;
	}

	if (out_stats != nullptr) *out_stats = stats;
	return result;
}

} // namespace Libs::Graphics::ShaderRecompiler::Spirv::VmmL1

#endif /* KYTY_SPIRV_VMM_L1_REWRITE_H_ */
