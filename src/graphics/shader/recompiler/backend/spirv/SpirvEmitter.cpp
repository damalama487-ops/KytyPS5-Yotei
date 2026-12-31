#include "graphics/shader/recompiler/backend/spirv/SpirvEmitter.h"

#include "common/assert.h"
#include "common/shaderEnv.h"
#include "graphics/shader/recompiler/backend/spirv/spirvEmitterInternal.h"
#include "graphics/shader/recompiler/backend/spirv/vmmL1Rewrite.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>

namespace Libs::Graphics::ShaderRecompiler::Spirv::Emitter {

uint32_t PerfVmmL1Mode() {
	static const uint32_t mode = [] {
		const char* v = Common::ShaderEnv::Read("KYTY_PERF_VMM_L1_CACHE");
		const auto  m = (v != nullptr && v[0] != '\0') ? static_cast<uint32_t>(std::strtoul(v, nullptr, 10)) : 0u;
		if (m != 0u) std::fprintf(stderr, "PERF_VMM_L1_CACHE mode=%u\n", m);
		return m;
	}();
	return mode;
}

bool PerfVmmPairNoAtomic() {
	static const bool on = [] {
		const char* v = Common::ShaderEnv::Read("KYTY_PERF_VMM_PAIR_NOATOMIC");
		const bool  e = (v != nullptr && v[0] == '1' && v[1] == '\0');
		if (e) std::fprintf(stderr, "PERF_VMM_PAIR_NOATOMIC enabled=1\n");
		return e;
	}();
	return on;
}

bool PerfVmmLogAll() {
	static const bool on = [] {
		const char* v = std::getenv("KYTY_DIAG_VMM_LOG_ALL");
		return (v != nullptr && v[0] == '1' && v[1] == '\0');
	}();
	return on;
}

} // namespace Libs::Graphics::ShaderRecompiler::Spirv::Emitter

namespace Libs::Graphics::ShaderRecompiler::Spirv {

namespace {

bool IsYoteiClothSolver(uint64_t shader_hash) {
	return shader_hash == 0xc2a548aaae05d492ull || shader_hash == 0x79b0066f0cd1f3cdull ||
	       shader_hash == 0x70e4b6d3c4da3b63ull || shader_hash == 0x0d379b929614fe48ull ||
	       shader_hash == 0x292d503e3264d620ull || shader_hash == 0x3a988f16f416723cull;
}

bool SeesOnlyOwnWorkgroup(const IR::Program& program, ShaderStageInputInfo input_info) {
	if (program.stage != ShaderType::Compute ||
	    (input_info.compute != nullptr && input_info.compute->lds_storage) ||
	    program.info.uses_gds || program.has_address_writes || !program.info.images.empty()) {
		return false;
	}
	bool found = false;
	for (const auto* block: program.blocks) {
		for (const auto& inst: *block) {
			const auto op     = inst.GetOpcode();
			const auto access = IR::BufferAccessOf(op);
			if (op == IR::ValueOpcode::DataCacheInvalidate ||
			    op == IR::ValueOpcode::StoreCompletion || access == IR::BufferAccess::Atomic) {
				return false;
			}
			if (access == IR::BufferAccess::Read) {
				const auto index = inst.Flags<IR::MemoryFlags>().index;
				if (index < program.memory_info.size()) {
					found |= program.memory_info[index].workgroup_coherent;
				}
			}
		}
	}
	return found;
}

[[noreturn]] void Fail(const IR::Program& program, const char* reason) {
	EXIT("SPIR-V validation failed: hash=0x%016" PRIx64 " stage=%u reason=%s\n",
	     program.shader_hash, static_cast<unsigned>(program.stage), reason);
	std::abort();
}

void ValidateNativeProgram(const IR::Program& program, bool lds_storage) {
	std::vector<bool> live_buffers(program.info.buffers.size());
	bool uses_lds = false;
	bool uses_gds = false;
	const auto uses_mapping = [](const auto& resource) {
		return resource.indirect_root != UINT32_MAX;
	};
	const bool srt_mapping = std::ranges::any_of(program.info.buffers, uses_mapping) ||
	                         std::ranges::any_of(program.info.images, uses_mapping) ||
	                         std::ranges::any_of(program.info.samplers, uses_mapping);
	bool read_const = false;
	const auto planning_only_handle = [&](const IR::Inst& handle) {
		return !handle.Uses().empty() &&
		       std::ranges::all_of(handle.Uses(), [&](const IR::Use& use) {
			       const auto op = use.user->GetOpcode();
			       if (op != IR::ValueOpcode::LoadAddressU32 &&
			           op != IR::ValueOpcode::ReadConstBuffer) {
				       return false;
			       }
			       const auto index = use.user->Flags<IR::MemoryFlags>().index;
			       return index < program.memory_info.size() &&
			              program.memory_info[index].planning_only;
		       });
	};
	// A GPU-selected descriptor: every use takes the V# from the handle's four dwords at run time, so the handle
	// has no dense resource. Loads, and the stores and atomics program validation admits through such a
	// descriptor (record-keyed stores, formatted stores), all qualify; an unpatched handle passed the
	// dense check below only when the shader had other buffers.
	const auto indirect_buffer_handle = [&](const IR::Inst& handle) {
		return program.info.uses_dma && handle.NumArgs() == 4u && !handle.Uses().empty() &&
		       std::ranges::all_of(handle.Uses(), [&](const IR::Use& use) {
			       if (IR::BufferAccessOf(use.user->GetOpcode()) == IR::BufferAccess::None) {
				       return false;
			       }
			       const auto index = use.user->Flags<IR::MemoryFlags>().index;
			       return index < program.memory_info.size() &&
			              program.memory_info[index].kind == IR::ResourceKind::IndirectBuffer;
		       });
	};
	const auto local_flat_handle = [&](const IR::Inst& handle) {
		return !handle.Uses().empty() &&
		       std::ranges::all_of(handle.Uses(), [&](const IR::Use& use) {
			       if (IR::AddressOpcodeInfoOf(use.user->GetOpcode()).access == IR::AddressAccess::None)
				       return false;
			       const auto index = use.user->Flags<IR::MemoryFlags>().index;
			       return index < program.memory_info.size() &&
			              program.memory_info[index].kind == IR::ResourceKind::FlatLocal;
		       });
	};
	for (const auto* block: program.blocks) {
		for (const auto& inst: *block) {
			const auto op = inst.GetOpcode();
			read_const |= op == IR::ValueOpcode::ReadConst;
			if (IR::BufferAccessOf(op) != IR::BufferAccess::None ||
			    IR::SharedAccessOf(op) != IR::SharedAccess::None ||
			    IR::AddressOpcodeInfoOf(op).access != IR::AddressAccess::None) {
				const auto index = inst.Flags<IR::MemoryFlags>().index;
				if (index >= program.memory_info.size()) {
					Fail(program, "typed shader contains invalid memory metadata");
				}
				const auto& memory = program.memory_info[index];
				if (!memory.planning_only) {
					uses_lds |= memory.kind == IR::ResourceKind::FlatLocal;
					if (IR::SharedAccessOf(op) != IR::SharedAccess::None) {
						if (memory.kind != IR::ResourceKind::Lds && memory.kind != IR::ResourceKind::Gds) {
							Fail(program, "typed shader contains invalid shared-memory metadata");
						}
						uses_gds |= memory.kind == IR::ResourceKind::Gds;
						uses_lds |= memory.kind == IR::ResourceKind::Lds;
					} else if (memory.kind == IR::ResourceKind::Buffer ||
					           memory.kind == IR::ResourceKind::ScalarBuffer) {
						if (memory.resource >= program.info.buffers.size()) {
							Fail(program, "typed shader contains an invalid buffer resource");
						}
						live_buffers[memory.resource] = true;
						for (const auto child: program.info.buffers[memory.resource].indirect_resources) {
							if (child >= program.info.buffers.size()) {
								Fail(program, "typed shader contains an invalid indirect buffer resource");
							}
							live_buffers[child] = true;
						}
					}
				}
			}
			const auto dense = inst.Flags<uint32_t>();
			switch (inst.GetOpcode()) {
				case IR::ValueOpcode::GetBufferResource:
					if (planning_only_handle(inst) || indirect_buffer_handle(inst)) {
						break;
					}
					if (dense >= program.info.buffers.size()) {
						Fail(program, "typed buffer handle has an invalid dense resource");
					}
					break;
				case IR::ValueOpcode::GetBufferResourceIndex:
					if (dense >= program.info.buffers.size()) {
						Fail(program, "typed buffer selector has an invalid dense resource");
					}
					break;
				case IR::ValueOpcode::GetAddressResource:
					if (planning_only_handle(inst)) {
						break;
					}
					if (inst.NumArgs() != 2 || (!program.info.uses_dma && !local_flat_handle(inst))) {
						Fail(program, "typed address handle has invalid DMA metadata");
					}
					break;
				case IR::ValueOpcode::GetScratchResource:
					if (inst.NumArgs() != 0 || program.scratch_dwords == 0) {
						Fail(program, "typed scratch handle has invalid shader metadata");
					}
					break;
				case IR::ValueOpcode::GetImageResource:
					if (dense >= program.info.images.size()) {
						Fail(program, "typed image handle has an invalid dense resource");
					}
					break;
				case IR::ValueOpcode::GetSamplerResource:
					if (dense >= program.info.samplers.size()) {
						Fail(program, "typed sampler handle has an invalid dense resource");
					}
					break;
				case IR::ValueOpcode::ReadConst: {
					const auto slot = inst.Arg(1).Resolve();
					if (!slot.IsImmediate() || slot.GetType() != IR::Type::U32 ||
					    slot.U32() >= program.srt_reads.size()) {
						Fail(program, "flattened SRT read has an invalid dense slot");
					}
					break;
				}
				default: break;
			}
		}
	}
	using Kind = IR::DescriptorBindingKind;
	std::array<uint32_t, static_cast<size_t>(Kind::Count)> expected {};
	auto& buffer_count = expected[static_cast<size_t>(Kind::Buffers)];
	for (uint32_t index = 0; index < program.info.buffers.size(); ++index) {
		const auto slot = live_buffers[index] ? buffer_count++ : UINT32_MAX;
		if (program.info.buffers[index].live != live_buffers[index] ||
		    program.info.buffers[index].descriptor_index != slot) {
			Fail(program, "native buffer descriptor index does not match shader topology");
		}
	}
	for (const auto& image: program.info.images) {
		const auto kind = IR::DescriptorBindingForImage(image);
		if (!kind.has_value()) {
			Fail(program, "native shader plan has an invalid image class");
		}
		if (image.heap) continue;
		if (image.mip_count == 0u ||
		    (image.mip_mode != IR::ImageMipMode::Dynamic && image.mip_count != 1u)) {
			Fail(program, "native shader plan has an invalid image mip descriptor count");
		}
		auto& count = expected[static_cast<size_t>(*kind)];
		if (image.descriptor_index != count) {
			Fail(program, "native image descriptor index does not match shader topology");
		}
		count += image.mip_count;
	}
	expected[static_cast<size_t>(Kind::Samplers)] = static_cast<uint32_t>(program.info.samplers.size());
	expected[static_cast<size_t>(Kind::Gds)] = uses_gds;
	expected[static_cast<size_t>(Kind::SharedMemory)] = uses_lds && lds_storage;
	expected[static_cast<size_t>(Kind::BdaPagetable)] = program.info.uses_dma;
	expected[static_cast<size_t>(Kind::FaultBuffer)] = IR::UsesFaultBuffer(program.info) || Emitter::ClampNanCheckBinding(program) ||
	                                                   Emitter::RtTripsCheckBinding(program); // KYTY_DIAG_RT_TRIPS, + KYTY_PERF_SRT_GPU_WORDS_VERIFY
	// Uniform const buffers (ShaderIR.h): ReadConst through FlattenedSrtUniform, mapping reads through FlattenedSrt.
	const bool srt_uniform = read_const && IR::ReadConstUniform(program.srt_reads.size());
	expected[static_cast<size_t>(Kind::FlattenedSrt)] = srt_uniform ? srt_mapping : (srt_mapping || read_const);
	expected[static_cast<size_t>(Kind::FlattenedSrtUniform)] = srt_uniform;
	expected[static_cast<size_t>(Kind::ShaderData)] =
	    program.bindings.ShaderDataDwords() != 0 && !program.bindings.UsesPushData();
	uint64_t descriptor_mask = 0;
	for (uint32_t index = 0; index < expected.size(); ++index) {
		if (expected[index] != 0) descriptor_mask |= uint64_t{1} << index;
	}
	if (program.bindings.descriptor_counts != expected ||
	    program.bindings.descriptor_mask != descriptor_mask) {
		Fail(program, "native descriptor counts do not match shader topology");
	}
	const auto shader_data_dwords = program.bindings.ShaderDataDwords();
	const auto& registers = program.info.user_data_registers;
	const bool has_dispatch_threads = program.bindings.dispatch_thread_dword != IR::PushData::NoStart;
	if ((program.bindings.UsesPushData() &&
	     !IR::PushData::CanFit(program.bindings.push_data_start_dword, shader_data_dwords)) ||
	    (has_dispatch_threads && (program.stage != ShaderType::Compute ||
	                              program.bindings.dispatch_thread_dword != registers.size())) ||
	    program.bindings.memory_offset_dword != registers.size() + (has_dispatch_threads ? 3u : 0u) ||
	    !std::is_sorted(registers.begin(), registers.end()) ||
	    std::adjacent_find(registers.begin(), registers.end()) != registers.end()) {
		Fail(program, "native shader-data layout is inconsistent");
	}
}

} // namespace

namespace {
std::atomic_bool g_image_min_lod {false};
} // namespace

void SetHostImageFeatures(const HostImageFeatures& features) {
	g_image_min_lod.store(features.min_lod, std::memory_order_relaxed);
}

HostImageFeatures GetHostImageFeatures() {
	return {.min_lod = g_image_min_lod.load(std::memory_order_relaxed)};
}

namespace {
std::atomic_bool g_exact_half {false};
std::atomic_bool g_exact_half_float64 {false};
} // namespace

void SetHostFloatFeatures(const HostFloatFeatures& features) {
	g_exact_half.store(features.exact_half, std::memory_order_relaxed);
	g_exact_half_float64.store(features.exact_half_float64, std::memory_order_relaxed);
}

HostFloatFeatures GetHostFloatFeatures() {
	return {.exact_half         = g_exact_half.load(std::memory_order_relaxed),
	        .exact_half_float64 = g_exact_half_float64.load(std::memory_order_relaxed)};
}

namespace {
// -1: KYTY_PERF_SPIRV_STORE_OUTLINE decides; 0/1: forced by SetSpirvStoreOutlineOverride (tests).
std::atomic_int g_store_outline_override {-1};
} // namespace

bool SpirvStoreOutlineEnabled() {
	static const bool environment = [] {
		const char* value = Common::ShaderEnv::Read("KYTY_PERF_SPIRV_STORE_OUTLINE");
		const bool  on    = value == nullptr || value[0] != '0'; // default on (=0 off)
		if (on) std::fprintf(stderr, "PERF_SPIRV_STORE_OUTLINE enabled\n");
		return on;
	}();
	const auto forced = g_store_outline_override.load(std::memory_order_relaxed);
	return forced < 0 ? environment : forced != 0;
}

void SetSpirvStoreOutlineOverride(std::optional<bool> enabled) {
	g_store_outline_override.store(enabled.has_value() ? (*enabled ? 1 : 0) : -1, std::memory_order_relaxed);
}

namespace {
std::atomic_bool g_formatted_switch_reference {false};
} // namespace

bool SpirvFormattedSwitchReference() {
	return g_formatted_switch_reference.load(std::memory_order_relaxed);
}

void SetSpirvFormattedSwitchReference(bool enabled) {
	g_formatted_switch_reference.store(enabled, std::memory_order_relaxed);
}

std::vector<uint32_t> EmitProgram(IR::Program& program, ShaderStageInputInfo input_info,
                                  uint32_t push_data_start_dword, const Profile& profile,
                                  bool emit_debug_info) {
	using namespace Emitter;

	if (program.stage != ShaderType::Compute && program.stage != ShaderType::Vertex &&
	    program.stage != ShaderType::Pixel && program.stage != ShaderType::Mesh &&
	    program.stage != ShaderType::Local && program.stage != ShaderType::TessellationControl &&
	    program.stage != ShaderType::TessellationEvaluation) {
		Fail(program, "binary SPIR-V emitter received an unsupported shader stage");
	}
	if (!program.srt_plan_complete || !program.resource_tracking_complete ||
	    !program.shader_info_complete) {
		Fail(program, "SPIR-V emitter requires a fully planned native shader program");
	}
	// The emitter's per-buffer table (memory_byte_offsets) holds MaxBuffers entries.
	if (program.info.buffers.size() > IR::ShaderInfo::MaxBuffers) {
		Fail(program, "native shader exceeds the buffer resource limit");
	}
	IR::ValidateProgram(program);
	program.bindings = {.push_data_start_dword = push_data_start_dword};
	EmitterState state(program, input_info, profile);
	state.ir4_enabled = Ir4EnabledForTwin(input_info);
	PlanCompactFunctionLds(state);
	if (emit_debug_info) {
		char name[64];
		std::snprintf(name, sizeof(name), "rdna2-%016" PRIx64 "-block-byte-pc-plus-one",
		              program.shader_hash);
		state.debug_source = state.builder.AddString(name);
		state.builder.EnableNames();
	}
	const auto* workgroup = ShaderWorkgroupInput(program.stage, input_info);
	state.lane_count =
	    workgroup != nullptr && program.wave_size == 64u && workgroup->host_subgroup_size == 32u
	        ? 2u
	        : 1u;
	const uint8_t cvar       = (program.stage == ShaderType::Compute && input_info.compute != nullptr)
	                               ? input_info.compute->compute_variant
	                               : 0u;
	const bool    pair_off   = (cvar & ComputeVariantPairOff) != 0;
	const bool    pair_force = (cvar & ComputeVariantPairForce) != 0;
	const uint32_t threads = workgroup == nullptr ? 0u
	                         : std::max(workgroup->threads_num[0], 1u) * std::max(workgroup->threads_num[1], 1u) *
	                               std::max(workgroup->threads_num[2], 1u);
	const bool listed = WavePairRequested(program.shader_hash);
	state.guardless = program.stage == ShaderType::Compute; // RobustBuffer (spirvEmitterMemory.cpp)
	const char* pair_reject = nullptr;
	bool        pair_ok     = false;
	if (state.lane_count == 2u && program.stage == ShaderType::Compute) {
		// Whole guest waves only; operations that address any lane of the wave (permute,
		// append/consume) and quad derivatives keep the two-lanes-per-invocation translation.
		if (threads == 0u || threads % 64u != 0u) pair_reject = "partial wave";
		// One invocation per guest lane: 1024 invocations leave 64 registers each (65536 per SM),
		// which measured slower than two lanes per invocation (fc6f8c56 1.92 -> 2.04 ms).
		else if (threads > 512u) pair_reject = "over 512 threads (register cap)";
		else if (state.program.info.compute_derivatives) pair_reject = "compute derivatives";
		else if (program.dispatcher_fallback) pair_reject = "dispatcher";
		else {
			for (const auto* block: program.blocks) {
				for (const auto& inst: *block) {
					switch (inst.GetOpcode()) {
						case IR::ValueOpcode::PermuteU32:
						case IR::ValueOpcode::BpermuteU32:
						case IR::ValueOpcode::DataAppend:
						case IR::ValueOpcode::DataConsume:
							pair_reject = IR::ValueOpcodeName(inst.GetOpcode()).data();
							break;
						default: break;
					}
				}
			}
		}
		pair_ok = (pair_reject == nullptr);
		if (!pair_off && (listed || program.pair_by_rule || pair_force)) {
			if (pair_ok) {
				state.lane_count = 1u;
				state.wave_pair  = true;
				// Barrier exchanges: one guest wave per workgroup only (larger groups' waves may branch apart).
				const bool spin = (cvar & ComputeVariantPairSpin) != 0;
				state.pair_barrier = threads == 64u && !spin;
				if (!listed && !pair_force) NoteRulePaired(program.shader_hash);
			}
			static std::atomic_uint rule_logged {0};
			if (listed || pair_force || rule_logged.fetch_add(1, std::memory_order_relaxed) < 64u) {
				std::fprintf(stderr, "WAVE64_PAIR hash=%016llx threads=%u %s%s%s%s%s\n",
				             static_cast<unsigned long long>(program.shader_hash), threads,
				             pair_ok ? "paired" : "kept two lanes: ", pair_ok ? "" : pair_reject,
				             state.pair_barrier ? " barrier" : "", listed ? "" : " (rule)",
				             pair_force ? " (forced)" : "");
			}
		}
	}
	if (program.stage == ShaderType::Compute) {
		const char* mode_str =
		    state.wave_pair ? "pair" : (state.lane_count == 2u ? "lanes" : (program.wave_size == 32u ? "wave32" : "ordinary"));
		const char* reason_str = program.wave_size != 64u
		                             ? "guest_wave32"
		                             : (!pair_ok ? pair_reject : (pair_off ? "forced_lanes" : "ok"));
		std::fprintf(stderr, "WAVE64_MODE hash=%016llx threads=%u wave=%u mode=%s variant=0x%02x pair_ok=%d reason=%s\n",
		             static_cast<unsigned long long>(program.shader_hash), threads, program.wave_size,
		             mode_str, static_cast<unsigned>(cvar), pair_ok ? 1 : 0,
		             reason_str != nullptr ? reason_str : "unknown");
	}
	const bool lds_storage = program.stage == ShaderType::Compute &&
	                         input_info.compute != nullptr && input_info.compute->lds_storage;
	const uint32_t vmm_req = PerfVmmL1Mode();
	const bool     per_access_coherence =
	    program.info.coherent_buffers && !program.info.buffer_writes &&
	    !program.info.coherent_narrow && !program.has_address_writes;
	// Wave 1+2 finding: VulkanMemoryModel regresses wave_pair shaders with heavy Workgroup atomics (e.g. 75cf672a,
	// b5783df9, Eval non-RT Probes). Allow wave_pair for known CS Cloth solvers under mode >= 2, or when
	// KYTY_PERF_VMM_PAIR_NOATOMIC=1 replaces the barrier-path atomics with plain Workgroup store/load.
	const bool vmm_safe_pair =
	    !state.wave_pair ||
	    (vmm_req >= 2u && IsYoteiClothSolver(program.shader_hash)) ||
	    (PerfVmmPairNoAtomic() && state.pair_barrier);
	if (vmm_req != 0u && vmm_safe_pair && program.stage == ShaderType::Compute &&
	    program.info.coherent_buffers && !lds_storage && !program.info.uses_gds &&
	    !per_access_coherence) {
		state.vmm_l1_mode = vmm_req;
	}
	DefineModule(state);
	ValidateNativeProgram(program, lds_storage);
	EmitProgram(state);
	if (state.subword_indirect_sites > 0u || state.subword_bda_sites > 0u) {
		std::fprintf(stderr, "SUBWORD_STORE hash=%016llx stage=%d variant=0x%02x direct=%d indirect=%u bda=%u\n",
		             static_cast<unsigned long long>(program.shader_hash),
		             static_cast<int>(program.stage),
		             static_cast<unsigned>(cvar),
		             state.subword_direct_used ? 1 : 0,
		             state.subword_indirect_sites,
		             state.subword_bda_sites);
	}
	if (state.native_half) DeclareNativeHalf(state);
	if (const char* block_cse = Common::ShaderEnv::Read("KYTY_PERF_BLOCK_CSE");
	    state.ir4_enabled && block_cse != nullptr && block_cse[0] == '1' && block_cse[1] == '\0') {
		state.builder.RunBlockCse();
	}
	state.builder.AddEntryPoint(ExecutionModelForStage(state.program.stage), state.main_func,
	                            "main", state.interface_variables);

	auto module = state.builder.Build();
	if (state.vmm_l1_mode != 0u) {
		const bool wg_relax = state.vmm_l1_mode >= 2u &&
		                      (IsYoteiClothSolver(program.shader_hash) ||
		                       SeesOnlyOwnWorkgroup(program, input_info));
		VmmL1::RewriteStats stats {};
		module = VmmL1::RewriteModule(module, state.vmm_workgroup_scope_id,
		                              state.vmm_device_scope_id, wg_relax, &stats);
		static std::atomic_uint vmm_logged {0};
		if (PerfVmmLogAll() || vmm_logged.fetch_add(1, std::memory_order_relaxed) < 64u) {
			std::fprintf(stderr,
			             "VMM_L1_CACHE hash=%016llx mode=%u wg_relax=%d coh_drop=%u plain_l1=%u vol_wg=%u vol_dev=%u store_dev=%u align=%u\n",
			             static_cast<unsigned long long>(program.shader_hash), state.vmm_l1_mode,
			             wg_relax ? 1 : 0, stats.dropped_coherent, stats.plain_loads_l1,
			             stats.volatile_loads_wg, stats.volatile_loads_dev, stats.stores_dev,
			             stats.aligned_preserved);
		}
	}
	return module;
}

} // namespace Libs::Graphics::ShaderRecompiler::Spirv
