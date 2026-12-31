#include "graphics/shader/recompiler/ir/passes/ShaderInfoCollection.h"

#include "common/assert.h"
#include "graphics/shader/recompiler/frontend/decode/ImageOps.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"

#include <algorithm>
#include <fmt/format.h>
#include <queue>
#include <unordered_map>
#include <unordered_set>

namespace Libs::Graphics::ShaderRecompiler::IR {
namespace {

[[noreturn]] void Fail(std::string_view message) {
	EXIT("shader info collection failed: %s", std::string(message).c_str());
	std::abort();
}

void AddInput(ShaderInfo& info, StageInputKind kind, uint32_t location, uint32_t components,
              std::string name, bool per_vertex = false) {
	const auto input = std::find_if(info.inputs.begin(), info.inputs.end(), [=](const auto& value) {
		return value.kind == kind && value.location == location;
	});
	if (input == info.inputs.end()) {
		info.inputs.push_back({kind, location, components, std::move(name), per_vertex});
	} else {
		input->component_count = std::max(input->component_count, components);
		input->per_vertex      = input->per_vertex || per_vertex;
	}
}

bool HasOutput(const ShaderInfo& info, StageOutputKind kind, uint32_t index) {
	return std::any_of(info.outputs.begin(), info.outputs.end(), [=](const auto& output) {
		return output.kind == kind && output.index == index;
	});
}

void AddOutput(ShaderInfo& info, StageOutputKind kind, uint32_t index, uint32_t location,
               std::string name) {
	if (!HasOutput(info, kind, index)) {
		info.outputs.push_back({kind, index, location, std::move(name)});
	}
}

void ValidateOptions(const Program& program, ShaderStageInputInfo input_info) {
	switch (program.stage) {
		case ShaderType::Vertex:
		case ShaderType::Local:
		case ShaderType::TessellationControl:
		case ShaderType::TessellationEvaluation:
		case ShaderType::Mesh:
			if (input_info.vertex->resources_num < 0 ||
			    input_info.vertex->resources_num > ShaderVertexInputInfo::RES_MAX) {
				return Fail("vertex resource count is out of range");
			}
			return;
		case ShaderType::Pixel:
			if (input_info.pixel->input_num > std::size(input_info.pixel->interpolator_settings)) {
				return Fail("pixel input count is out of range");
			}
			return;
		case ShaderType::Compute:
			if (input_info.compute->thread_ids_num < 0 || input_info.compute->thread_ids_num > 3) {
				return Fail("compute thread ID count is out of range");
			}
			return;
		default: return Fail("unsupported shader stage for info collection");
	}
}


void CollectVertexInputs(const ShaderVertexInputInfo* vertex, ShaderInfo& info,
                         const std::array<uint8_t, 32>& used_components) {
	AddInput(info, StageInputKind::VertexIndex, 0, 1, "gl_VertexIndex");
	AddInput(info, StageInputKind::InstanceIndex, 0, 1, "gl_InstanceIndex");
	for (uint32_t attr = 0; attr < static_cast<uint32_t>(vertex->resources_num); attr++) {
		if (used_components[attr] != 0) {
			AddInput(info, StageInputKind::Parameter, attr, used_components[attr],
			         fmt::format("in_attr_{}", attr));
		}
	}
}

void CollectPixelInputs(const ShaderPixelInputInfo* pixel, ShaderInfo& info,
                        std::array<bool, 32>& per_vertex,
                        const std::array<uint8_t, 32>& used_components) {
	if (pixel->HasPositionInput()) {
		AddInput(info, StageInputKind::FragCoord, 0, 4, "gl_FragCoord");
	}
	if (pixel->ps_front_face) {
		AddInput(info, StageInputKind::FrontFacing, 0, 1, "gl_FrontFacing");
	}
	// Mixed interpolation modes share raw vertices at their guest export slot.
	// Rectangle expansion alone supplies separate flat and smooth outputs.
	for (uint32_t input = 0; input < pixel->input_num; input++) {
		for (uint32_t alias = 0; alias < pixel->input_num; alias++) {
			const bool same_mode = ShaderPixelParameterIsFlat(*pixel, input) ==
			                       ShaderPixelParameterIsFlat(*pixel, alias);
			if (ShaderPixelParameterMappedLocation(*pixel, input) ==
			        ShaderPixelParameterMappedLocation(*pixel, alias) &&
			    (pixel->parameter_mode != ShaderPixelParameterMode::Rectangle || same_mode)) {
				per_vertex[input] = per_vertex[input] || per_vertex[alias] || !same_mode;
			}
		}
	}
	for (uint32_t input = 0; input < pixel->input_num; input++) {
		AddInput(info, StageInputKind::Parameter, input, 4, fmt::format("in_param_{}", input),
		         per_vertex[input]);
	}
	for (uint32_t input = 0; input < pixel->input_num; input++) {
		if (used_components[input] != 0 && per_vertex[input] &&
		    !ShaderPixelParameterIsFlat(*pixel, input)) {
			const auto kind = pixel->ps_no_perspective ? StageInputKind::BaryCoordNoPerspective
			                                           : StageInputKind::BaryCoordSmooth;
			AddInput(info, kind, 0, 3,
			         pixel->ps_no_perspective ? "gl_BaryCoordNoPerspKHR" : "gl_BaryCoordKHR");
			break;
		}
	}
}

void CollectComputeInputs(const ShaderComputeInputInfo* compute, ShaderInfo& info) {
	if (compute->group_id[0] || compute->group_id[1] || compute->group_id[2]) {
		AddInput(info, StageInputKind::WorkgroupId, 0, 3, "gl_WorkGroupID");
	}
	if (compute->thread_ids_num > 0) {
		AddInput(info, StageInputKind::LocalInvocationId, 0, 3, "gl_LocalInvocationID");
	}
	if (compute->thread_ids_num > 0 || compute->tg_size_en) {
		AddInput(info, StageInputKind::LocalInvocationIndex, 0, 1, "gl_LocalInvocationIndex");
	}
	if (compute->dispatch_thread_dimensions) {
		AddInput(info, StageInputKind::GlobalInvocationId, 0, 3, "gl_GlobalInvocationID");
	}
}

void AddBuiltinInput(ShaderInfo& info, StageInputKind kind) {
	switch (kind) {
		case StageInputKind::VertexIndex:
			AddInput(info, kind, 0, 1, "gl_VertexIndex");
			break;
		case StageInputKind::InstanceIndex:
			AddInput(info, kind, 0, 1, "gl_InstanceIndex");
			break;
		case StageInputKind::InvocationId:
			AddInput(info, kind, 0, 1, "gl_InvocationID");
			break;
		case StageInputKind::PrimitiveId:
			AddInput(info, kind, 0, 1, "gl_PrimitiveID");
			break;
		case StageInputKind::TessCoord: AddInput(info, kind, 0, 3, "gl_TessCoord"); break;
		case StageInputKind::FragCoord: AddInput(info, kind, 0, 4, "gl_FragCoord"); break;
		case StageInputKind::FrontFacing:
			AddInput(info, kind, 0, 1, "gl_FrontFacing");
			break;
		case StageInputKind::Layer: AddInput(info, kind, 0, 1, "gl_Layer"); break;
		case StageInputKind::SampleId: AddInput(info, kind, 0, 1, "gl_SampleID"); break;
		case StageInputKind::BaryCoordSmoothSample:
			AddInput(info, StageInputKind::SampleId, 0, 1, "gl_SampleID");
			[[fallthrough]];
		case StageInputKind::BaryCoordSmooth:
		case StageInputKind::BaryCoordSmoothCentroid:
			AddInput(info, StageInputKind::BaryCoordSmooth, 0, 3, "gl_BaryCoordKHR");
			break;
		case StageInputKind::BaryCoordNoPerspective:
			AddInput(info, kind, 0, 3, "gl_BaryCoordNoPerspKHR");
			break;
		case StageInputKind::WorkgroupId:
			AddInput(info, kind, 0, 3, "gl_WorkGroupID");
			break;
		case StageInputKind::LocalInvocationId:
			AddInput(info, kind, 0, 3, "gl_LocalInvocationID");
			break;
		case StageInputKind::LocalInvocationIndex:
			AddInput(info, kind, 0, 1, "gl_LocalInvocationIndex");
			break;
		case StageInputKind::GlobalInvocationId:
			AddInput(info, kind, 0, 3, "gl_GlobalInvocationID");
			break;
		case StageInputKind::PackedAncillary:
		case StageInputKind::Parameter:
		// Draw parameters are emitter-only (GPU indirect vertex variant).
		case StageInputKind::BaseVertex:
		case StageInputKind::BaseInstance:
		case StageInputKind::DrawIndex: break;
	}
}

void CollectOutput(const Program& program, ShaderStageInputInfo input_info,
                   ShaderInfo& info, const Inst& inst) {
	const bool alpha_remap = program.stage == ShaderType::Pixel &&
	                         input_info.pixel->alpha_blend_source != ShaderAlphaBlendSource::None;
	const auto& export_info = program.export_info[inst.Flags<ExportFlags>().index];
	if (export_info.kind == ExportTargetKind::MrtZ) {
		if (program.stage == ShaderType::Pixel && (export_info.en & 0x1u) != 0 &&
		    input_info.pixel->ps_depth_export_enable) {
			AddOutput(info, StageOutputKind::Depth, 0, 0, "gl_FragDepth");
		}
		if (program.stage == ShaderType::Pixel && (export_info.en & 0x4u) != 0 &&
		    input_info.pixel->ps_sample_mask_export_enable) {
			AddOutput(info, StageOutputKind::SampleMask, 0, 0, "gl_SampleMask");
		}
		return;
	}
	if (export_info.en == 0) {
		return;
	}
	switch (export_info.kind) {
		case ExportTargetKind::Position:
			if (export_info.index == 0) {
				AddOutput(info, StageOutputKind::Position, 0, 0, "out_position");
				break;
			}
			if (export_info.compr) {
				return Fail("compressed auxiliary position export is unsupported");
			}
			for (uint32_t component = 0; component < 4; component++) {
				if ((export_info.en & (1u << component)) == 0) {
					continue;
				}
				const auto output = DecodePositionExportComponent(
				    input_info.vertex->pa_cl_vs_out_cntl, export_info.index, component);
				if (output.viewport) {
					AddOutput(info, StageOutputKind::ViewportIndex, 0, 0, "gl_ViewportIndex");
				}
				if (output.point_size) {
					AddOutput(info, StageOutputKind::PointSize, 0, 0, "gl_PointSize");
				}
				if (output.layer) {
					AddOutput(info, StageOutputKind::Layer, 0, 0, "gl_Layer");
				}
				if (output.clip_distance != UINT32_MAX) {
					AddOutput(info, StageOutputKind::ClipDistance, output.clip_distance, 0,
					          "gl_ClipDistance");
				}
				if (output.cull_distance != UINT32_MAX) {
					AddOutput(info, StageOutputKind::CullDistance, output.cull_distance, 0,
					          "gl_CullDistance");
				}
			}
			break;
		case ExportTargetKind::Parameter:
			AddOutput(info, StageOutputKind::Parameter, export_info.index,
			          export_info.index, fmt::format("out_param_{}", export_info.index));
			break;
		case ExportTargetKind::Mrt: {
			if (alpha_remap && export_info.index != 0) {
				break;
			}
			const auto slot = input_info.pixel->dual_source_blending
			                      ? 0u : ShaderPixelExportTarget(input_info.pixel->target_shader_mask,
			                                                    export_info.index);
			if (slot >= 8) {
				break;
			}
			AddOutput(info, StageOutputKind::Mrt, export_info.index, slot,
			          fmt::format("out_mrt_{}", export_info.index));
			if (alpha_remap) {
				AddOutput(info, StageOutputKind::Mrt, 1, 0, "out_mrt_1");
			}
			break;
		}
		default: break;
	}
}

struct InputUsage {
	std::array<uint8_t, 32> components {};
	std::array<bool, 32> per_vertex {};
	std::array<bool, NumScalarRegs> user_data {};
	std::array<StageInputKind, static_cast<size_t>(StageInputKind::Parameter)> builtins {};
	uint32_t builtin_mask = 0;
	uint32_t builtin_count = 0;

	void AddBuiltin(StageInputKind kind) {
		const auto bit = 1u << static_cast<uint32_t>(kind);
		if ((builtin_mask & bit) == 0) {
			builtin_mask |= bit;
			builtins[builtin_count++] = kind;
		}
	}
};

uint32_t ExactPvSpatialComponents(Decoder::ImageDimension dim) {
	switch (dim) {
		case Decoder::ImageDimension::Dim1D:
		case Decoder::ImageDimension::Dim1DArray: return 1u;
		case Decoder::ImageDimension::Dim2D:
		case Decoder::ImageDimension::Dim2DArray:
		case Decoder::ImageDimension::Dim2DMsaa:
		case Decoder::ImageDimension::Dim2DMsaaArray: return 2u;
		case Decoder::ImageDimension::Dim3D: return 3u;
		default: return 2u;
	}
}

uint32_t ExactPvCoordStart(const MemoryInfo& mem) {
	uint32_t cursor = 0;
	if (mem.image_sample_flags & Decoder::ImageSampleFlagOffset) cursor++;
	if (mem.image_sample_flags & Decoder::ImageSampleFlagBias) cursor++;
	if (mem.image_sample_flags & Decoder::ImageSampleFlagCompare) cursor++;
	if (mem.image_sample_flags & Decoder::ImageSampleFlagDerivative) {
		cursor += 2u * ExactPvSpatialComponents(mem.image_dimension);
	}
	return cursor;
}

bool ExactPvIsImplicitLodSample(const MemoryInfo& mem) {
	constexpr uint32_t ExplicitMask = Decoder::ImageSampleFlagLod |
	                                  Decoder::ImageSampleFlagDerivative |
	                                  Decoder::ImageSampleFlagLevelZero;
	return (mem.image_sample_flags & ExplicitMask) == 0u;
}

bool ExactPvIsFracOp(ValueOpcode op) {
	return op == ValueOpcode::FPFract32 || op == ValueOpcode::FPFract64;
}

bool ExactPvIsIntPartOp(ValueOpcode op) {
	switch (op) {
		case ValueOpcode::FPFloor32:
		case ValueOpcode::FPCeil32:
		case ValueOpcode::FPTrunc32:
		case ValueOpcode::FPRoundEven32:
		case ValueOpcode::FPFloor64:
		case ValueOpcode::FPCeil64:
		case ValueOpcode::FPTrunc64:
		case ValueOpcode::ConvertS32F32:
		case ValueOpcode::ConvertU32F32: return true;
		default: return false;
	}
}

bool ExactPvIsPropagatableOp(ValueOpcode op) {
	switch (op) {
		case ValueOpcode::Identity:
		case ValueOpcode::Phi:
		case ValueOpcode::BitCastU32F32:
		case ValueOpcode::BitCastF32U32:
		case ValueOpcode::BitCastU16F16:
		case ValueOpcode::BitCastF16U16:
		case ValueOpcode::BitCastU64F64:
		case ValueOpcode::BitCastF64U64:
		case ValueOpcode::ConvertU16U32:
		case ValueOpcode::ConvertU32U16:
		case ValueOpcode::ConvertU8U32:
		case ValueOpcode::ConvertU32U8:
		case ValueOpcode::ConvertF32F16:
		case ValueOpcode::ConvertF16F32:
		case ValueOpcode::ConvertF32S32:
		case ValueOpcode::ConvertF32U32:
		case ValueOpcode::ConvertF64S32:
		case ValueOpcode::ConvertF64U32:
		case ValueOpcode::ConvertF32F64:
		case ValueOpcode::ConvertF64F32:
		case ValueOpcode::HalfToF32Arith:
		case ValueOpcode::F32ToHalfArith:
		case ValueOpcode::HalfPkAdd:
		case ValueOpcode::HalfPkMul:
		case ValueOpcode::HalfPkFma:
		case ValueOpcode::HalfPkMin:
		case ValueOpcode::HalfPkMax:
		case ValueOpcode::HalfPkSaturate:
		case ValueOpcode::FPAbs32:
		case ValueOpcode::FPNeg32:
		case ValueOpcode::FPSaturate32:
		case ValueOpcode::FPAdd32:
		case ValueOpcode::FPSub32:
		case ValueOpcode::FPMul32:
		case ValueOpcode::FPFma32:
		case ValueOpcode::FPMad32:
		case ValueOpcode::FPMin32:
		case ValueOpcode::FPMax32:
		case ValueOpcode::FPMinTri32:
		case ValueOpcode::FPMaxTri32:
		case ValueOpcode::FPMedTri32:
		case ValueOpcode::FPRecip32:
		case ValueOpcode::FPRecipIFlag32:
		case ValueOpcode::FPAdd64:
		case ValueOpcode::FPMul64:
		case ValueOpcode::FPFma64:
		case ValueOpcode::FPMin64:
		case ValueOpcode::FPMax64:
		case ValueOpcode::FPLdexp:
		case ValueOpcode::FPFloor32:
		case ValueOpcode::FPCeil32:
		case ValueOpcode::FPTrunc32:
		case ValueOpcode::FPRoundEven32:
		case ValueOpcode::FPFract32:
		case ValueOpcode::FPFloor64:
		case ValueOpcode::FPCeil64:
		case ValueOpcode::FPTrunc64:
		case ValueOpcode::FPFract64:
		case ValueOpcode::ConvertS32F32:
		case ValueOpcode::ConvertU32F32:
		case ValueOpcode::SelectU32:
		case ValueOpcode::SelectF32:
		case ValueOpcode::SelectF64:
		case ValueOpcode::IAdd32:
		case ValueOpcode::ISub32:
		case ValueOpcode::IMul32:
		case ValueOpcode::UDiv32:
		case ValueOpcode::SMulHi:
		case ValueOpcode::UMulHi:
		case ValueOpcode::IAbs32:
		case ValueOpcode::ShiftLeftLogical32:
		case ValueOpcode::ShiftRightLogical32:
		case ValueOpcode::ShiftRightArithmetic32:
		case ValueOpcode::BitwiseAnd32:
		case ValueOpcode::BitwiseOr32:
		case ValueOpcode::BitwiseXor32:
		case ValueOpcode::BitwiseNot32:
		case ValueOpcode::BitFieldInsert:
		case ValueOpcode::BitFieldUExtract:
		case ValueOpcode::BitFieldSExtract:
		case ValueOpcode::SMin32:
		case ValueOpcode::UMin32:
		case ValueOpcode::SMax32:
		case ValueOpcode::UMax32:
		case ValueOpcode::SMinTri32:
		case ValueOpcode::UMinTri32:
		case ValueOpcode::SMaxTri32:
		case ValueOpcode::UMaxTri32:
		case ValueOpcode::SMedTri32:
		case ValueOpcode::UMedTri32:
		case ValueOpcode::ReadFirstLane:
		case ValueOpcode::ReadLane:
		case ValueOpcode::CompositeConstructU32x2:
		case ValueOpcode::CompositeExtractU32x2:
		case ValueOpcode::CompositeConstructF32x2:
		case ValueOpcode::PackHalf2x16:
		case ValueOpcode::PackFloat2x16Rtz: return true;
		default: return false;
	}
}

// Detects smooth perspective f32 pixel input channels that split a scalar through both
// fractional (Fract) and discrete integer (Floor/Ceil/Trunc/Round/FToI/FToU) operations
// into >=2 spatial UV coordinates of an implicit-LOD ImageSampleRaw (e.g. flipbook/atlas
// cell selection where host +/-1 ULP interpolation drift jumps across cell borders).
bool ScalarFeedsAtlasImplicitUv(const Program& program, const std::vector<const Inst*>& attrs) {
	constexpr uint8_t  kPlain    = 1u;
	constexpr uint8_t  kFrac     = 2u;
	constexpr uint8_t  kInt      = 4u;
	constexpr uint8_t  kDisc     = kFrac | kInt;
	constexpr uint32_t kMaxSteps = 4096u;

	std::unordered_map<const Inst*, uint8_t>             seen;
	std::queue<const Inst*>                              queue;
	std::unordered_map<const Inst*, std::array<uint8_t, 4>> sample_uv;
	for (const auto* inst: attrs) {
		seen[inst] |= kPlain;
		queue.push(inst);
	}
	uint32_t steps = 0;
	while (!queue.empty() && steps++ < kMaxSteps) {
		const auto*   cur = queue.front();
		queue.pop();
		const uint8_t state = seen[cur];
		for (const auto& use: cur->Uses()) {
			const auto* user = use.user;
			const auto  op   = user->GetOpcode();
			if (op == ValueOpcode::MakeImageAddress) {
				if ((state & kDisc) == 0u) continue;
				for (const auto& addr_use: user->Uses()) {
					if (addr_use.user->GetOpcode() != ValueOpcode::ImageSampleRaw) continue;
					const auto mem_idx = addr_use.user->Flags<MemoryFlags>().index;
					if (mem_idx >= program.memory_info.size()) continue;
					const auto& mem = program.memory_info[mem_idx];
					if (!ExactPvIsImplicitLodSample(mem)) continue;
					const uint32_t c0 = ExactPvCoordStart(mem);
					const uint32_t sp = ExactPvSpatialComponents(mem.image_dimension);
					if (use.operand >= c0 && use.operand < c0 + sp && (use.operand - c0) < 4u) {
						sample_uv[addr_use.user][use.operand - c0] |= state;
					}
				}
				continue;
			}
			// Do not propagate taint through Select condition operand.
			if ((op == ValueOpcode::SelectU32 || op == ValueOpcode::SelectF32 ||
			     op == ValueOpcode::SelectF64) &&
			    use.operand == 0u) {
				continue;
			}
			if (!ExactPvIsPropagatableOp(op)) continue;
			uint8_t next = state;
			if (ExactPvIsFracOp(op)) next |= kFrac;
			if (ExactPvIsIntPartOp(op)) next |= kInt;
			auto& prev = seen[user];
			if ((prev | next) != prev) {
				prev |= next;
				queue.push(user);
			}
		}
	}
	for (const auto& [sample, coords]: sample_uv) {
		(void)sample;
		uint32_t uv_hit   = 0;
		uint8_t  combined = 0;
		for (uint32_t c = 0; c < 4u; c++) {
			if ((coords[c] & kDisc) != 0u) {
				uv_hit++;
				combined |= coords[c];
			}
		}
		if (uv_hit >= 2u && (combined & kFrac) != 0u && (combined & kInt) != 0u) {
			return true;
		}
	}
	return false;
}

void CollectExactPerVertexPixelInputs(Program& program, const ShaderPixelInputInfo* pixel,
                                      std::array<bool, 32>& per_vertex) {
	if (pixel == nullptr || pixel->ps_no_perspective ||
	    pixel->parameter_mode == ShaderPixelParameterMode::Rectangle) {
		return;
	}
	std::array<bool, 32> loc_blocked {};
	for (uint32_t input = 0; input < pixel->input_num; input++) {
		const uint32_t loc = ShaderPixelParameterMappedLocation(*pixel, input);
		if (ShaderPixelParameterIsFlat(*pixel, input) ||
		    ShaderPixelParameterIsCustom(*pixel, input) || per_vertex[input]) {
			loc_blocked[loc] = true;
		}
	}
	bool any_implicit_sample = false;
	std::array<std::array<std::vector<const Inst*>, 4>, 32> attr_insts {};
	for (const auto* block: program.blocks) {
		for (const auto& inst: *block) {
			const auto op = inst.GetOpcode();
			if (op == ValueOpcode::GetAttribute) {
				const uint32_t a = inst.Arg(0).U32();
				const uint32_t c = inst.Arg(1).U32();
				if (a < 32u && c < 4u) attr_insts[a][c].push_back(&inst);
			} else if (op == ValueOpcode::ImageSampleRaw) {
				const auto mem_idx = inst.Flags<MemoryFlags>().index;
				if (mem_idx < program.memory_info.size() &&
				    ExactPvIsImplicitLodSample(program.memory_info[mem_idx])) {
					any_implicit_sample = true;
				}
			}
		}
	}
	if (!any_implicit_sample) return;

	std::array<bool, 32> promote_loc {};
	for (uint32_t input = 0; input < pixel->input_num; input++) {
		const uint32_t loc = ShaderPixelParameterMappedLocation(*pixel, input);
		if (loc_blocked[loc] || promote_loc[loc]) continue;
		for (uint32_t chan = 0; chan < 4u; chan++) {
			if (attr_insts[input][chan].empty()) continue;
			if (ScalarFeedsAtlasImplicitUv(program, attr_insts[input][chan])) {
				promote_loc[loc] = true;
				break;
			}
		}
	}
	for (uint32_t input = 0; input < pixel->input_num; input++) {
		const uint32_t loc = ShaderPixelParameterMappedLocation(*pixel, input);
		if (promote_loc[loc]) {
			per_vertex[input] = true;
			program.exact_per_vertex_mask |= (1u << input);
		}
	}
}

void Visit(Program& program, ShaderStageInputInfo input_info, InputUsage& inputs,
           const Inst& inst) {
	auto& info = program.info;
	const auto op = inst.GetOpcode();
	const auto buffer_access = BufferAccessOf(op);
	const auto address_access = AddressOpcodeInfoOf(op).access;
	const auto shared_access = SharedAccessOf(op);
	info.float64 |= inst.GetType() == Type::F64;
	info.buffer_int64_atomics |= buffer_access == BufferAccess::Atomic &&
	                             inst.GetType() == Type::U64;
	// Buffer stores and atomics of any kind (BDA stores: Program::has_address_writes; scratch is per lane).
	info.buffer_writes |= buffer_access == BufferAccess::Write || buffer_access == BufferAccess::Atomic;
	if (buffer_access != BufferAccess::None || address_access != AddressAccess::None ||
	    shared_access != SharedAccess::None) {
		const auto index = inst.Flags<MemoryFlags>().index;
		if (index >= program.memory_info.size()) {
			return Fail("typed shader contains invalid memory metadata");
		}
		const auto& memory = program.memory_info[index];
		const auto kind = memory.kind;
		if (!memory.planning_only) {
			info.uses_lds |= kind == ResourceKind::FlatLocal;
			if (shared_access != SharedAccess::None) {
				info.uses_lds |= kind == ResourceKind::Lds;
				info.uses_gds |= kind == ResourceKind::Gds;
			} else if (kind == ResourceKind::Buffer || kind == ResourceKind::ScalarBuffer) {
				if (memory.resource >= info.buffers.size()) {
					return Fail("buffer operation has invalid resource metadata");
				}
				info.buffers[memory.resource].live = true;
				for (const auto child: info.buffers[memory.resource].indirect_resources) {
					if (child >= info.buffers.size()) {
						return Fail("indirect buffer operation has invalid resource metadata");
					}
					info.buffers[child].live = true;
				}
			}
		}
		if (address_access != AddressAccess::None) {
			if (kind == ResourceKind::Scratch || kind == ResourceKind::FlatLocal) {
				if (program.scratch_dwords == 0) {
					return Fail("scratch operation has no per-thread storage");
				}
				info.function_scratch = true;
				info.function_lds |= kind == ResourceKind::FlatLocal &&
				                     program.stage != ShaderType::Compute && program.stage != ShaderType::Mesh;
			} else if (address_access == AddressAccess::Write) {
				return Fail("writable FLAT/GLOBAL addresses require GPU ownership tracking");
			} else {
				info.coherent_buffers |= memory.coherent;
			}
		}
		if (buffer_access != BufferAccess::None) {
			if (kind == ResourceKind::IndirectBuffer && op != ValueOpcode::ReadConstBuffer) {
				info.subgroup_local_invocation_id = true;
			}
			if (kind == ResourceKind::Buffer) {
				info.coherent_buffers |= memory.coherent;
				info.buffer_int64_atomics |= memory.IsCoherentBufferPairLoad(op);
				if (memory.resource >= info.buffers.size()) {
					return Fail("buffer operation has invalid resource metadata");
				}
				const auto collect_element = [&](uint32_t resource) {
					auto selected = memory;
					selected.resource = resource;
					const auto bits = StorageBufferElementBits(program, selected);
					info.buffer_u8 |= bits == 8u;
					info.buffer_u16 |= bits == 16u;
					info.coherent_narrow |= selected.coherent && bits != 32u;
				};
				collect_element(memory.resource);
				for (const auto child: info.buffers[memory.resource].indirect_resources)
					collect_element(child);
				if ((info.buffers[memory.resource].packed_stride & (1u << 20u)) != 0u) {
					if (program.stage != ShaderType::Compute) {
						return Fail("buffer ADD_TID is only valid for compute shaders");
					}
					info.subgroup_local_invocation_id = true;
				}
			}
		}
		if (shared_access != SharedAccess::None) {
			if (kind != ResourceKind::Lds && kind != ResourceKind::Gds) {
				return Fail("shared operation has invalid resource kind");
			}
			if (shared_access == SharedAccess::Atomic && SharedComponentCount(op) == 2u) {
				if (kind != ResourceKind::Lds || program.stage != ShaderType::Compute) {
					return Fail("64-bit shared atomics require compute LDS");
				}
				info.shared_int64_atomics = true;
			}
			info.function_lds |= kind == ResourceKind::Lds &&
			                     program.stage != ShaderType::Compute && program.stage != ShaderType::Mesh;
			if (shared_access == SharedAccess::Append || shared_access == SharedAccess::Consume) {
				info.subgroup_shuffle = true;
				info.subgroup_local_invocation_id = true;
			}
		}
	}
	switch (inst.GetOpcode()) {
		case ValueOpcode::GetAttribute:
		case ValueOpcode::GetAttributeF16: {
			if (!inst.Arg(0).IsImmediate() || inst.Arg(0).GetType() != Type::U32 ||
			    !inst.Arg(1).IsImmediate() || inst.Arg(1).GetType() != Type::U32) {
				return Fail("typed attribute reference is not constant");
			}
			if ((program.stage == ShaderType::Vertex ||
			     program.stage == ShaderType::Local) &&
			    (inst.Arg(1).U32() >= 4u ||
			     inst.Arg(0).U32() >=
			         static_cast<uint32_t>(input_info.vertex->resources_num))) {
				return Fail("vertex input reference is out of range");
			}
			if (program.stage == ShaderType::Pixel &&
			    (inst.Arg(1).U32() >= 4u ||
			     inst.Arg(0).U32() >= input_info.pixel->input_num)) {
				return Fail("pixel input reference is out of range");
			}
			if (program.stage == ShaderType::Vertex || program.stage == ShaderType::Local ||
			    program.stage == ShaderType::Pixel) {
				auto& components = inputs.components[inst.Arg(0).U32()];
				components = std::max(components, static_cast<uint8_t>(inst.Arg(1).U32() + 1u));
			}
			if (inst.GetOpcode() == ValueOpcode::GetAttributeF16) {
				if (program.stage != ShaderType::Pixel || !inst.Arg(2).IsImmediate()) {
					return Fail("f16 attribute reference is invalid");
				}
				// FP16_INTERP_MODE packs two halves per dword, so smooth inputs blend unpacked
				// vertices; flat inputs unpack the provoking vertex.
				const auto input = inst.Arg(0).U32();
				inputs.per_vertex[input] |= !ShaderPixelParameterIsFlat(*input_info.pixel, input);
			}
			break;
		}
		case ValueOpcode::GetInterpolationParameter: {
			if (program.stage != ShaderType::Pixel || !inst.Arg(0).IsImmediate() ||
			    inst.Arg(0).GetType() != Type::U32 || !inst.Arg(1).IsImmediate() ||
			    inst.Arg(1).GetType() != Type::U32 || !inst.Arg(2).IsImmediate() ||
			    inst.Arg(2).GetType() != Type::U32) {
				return Fail("interpolation parameter reference is invalid");
			}
			if (inst.Arg(0).U32() >= input_info.pixel->input_num ||
			    inst.Arg(1).U32() >= 4u || inst.Arg(2).U32() >= 3u) {
				return Fail("interpolation parameter reference is out of range");
			}
			const auto input = inst.Arg(0).U32();
			inputs.per_vertex[input] |= inst.Arg(2).U32() < 2u ||
			                            !ShaderPixelParameterIsFlat(*input_info.pixel, input);
			break;
		}
		case ValueOpcode::GetBuiltin: {
			if (!inst.Arg(0).IsImmediate() || inst.Arg(0).GetType() != Type::U32 ||
			    !inst.Arg(1).IsImmediate() || inst.Arg(1).GetType() != Type::U32) {
				return Fail("typed builtin reference is not constant");
			}
			const auto kind      = static_cast<StageInputKind>(inst.Arg(0).U32());
			const auto component = inst.Arg(1).U32();
			switch (kind) {
				case StageInputKind::PackedAncillary:
					return Fail("packed pixel ancillary input has an unsupported live use");
				case StageInputKind::Layer:
				case StageInputKind::SampleId:
					if (program.stage != ShaderType::Pixel || component != 0u) {
						return Fail("typed pixel scalar input is invalid");
					}
					break;
				case StageInputKind::VertexIndex:
				case StageInputKind::InvocationId:
				case StageInputKind::PrimitiveId:
				case StageInputKind::InstanceIndex:
				case StageInputKind::FrontFacing:
				case StageInputKind::LocalInvocationIndex:
					if (component != 0u) {
						return Fail("typed scalar builtin component is out of range");
					}
					break;
				case StageInputKind::FragCoord:
					if (component >= 4u) {
						return Fail("typed fragment-coordinate component is out of range");
					}
					break;
				case StageInputKind::BaryCoordSmooth:
				case StageInputKind::BaryCoordSmoothSample:
				case StageInputKind::BaryCoordSmoothCentroid:
				case StageInputKind::BaryCoordNoPerspective:
					if (component >= 2u) {
						return Fail("typed barycentric component is out of range");
					}
					break;
				case StageInputKind::TessCoord:
				case StageInputKind::WorkgroupId:
				case StageInputKind::LocalInvocationId:
				case StageInputKind::GlobalInvocationId:
					if (component >= 3u) {
						return Fail("typed invocation builtin component is out of range");
					}
					break;
				case StageInputKind::Parameter:
				default: return Fail("typed builtin kind is invalid");
			}
			inputs.AddBuiltin(kind);
			break;
		}
		case ValueOpcode::SetAttribute: {
			const auto index = inst.Flags<ExportFlags>().index;
			if (index >= program.export_info.size()) {
				return Fail("typed export metadata index is out of range");
			}
			const auto& exp = program.export_info[index];
			if (exp.kind == ExportTargetKind::Position && exp.index != 0 && exp.en != 0 &&
			    program.stage != ShaderType::Vertex && program.stage != ShaderType::Mesh &&
			    program.stage != ShaderType::TessellationEvaluation) {
				return Fail("auxiliary position export requires a vertex, mesh, or "
				            "tessellation evaluation shader");
			}
			info.pixel_valid_mask |= program.stage == ShaderType::Pixel && exp.vm;
			CollectOutput(program, input_info, info, inst);
			break;
		}
		case ValueOpcode::GetUserData: {
			if (!inst.HasUses()) break;
			if (inst.Arg(0).GetType() != Type::ScalarReg) {
				return Fail("typed shader contains an invalid user-data register");
			}
			const auto index = RegIndex(inst.Arg(0).ScalarRegister());
			if (index >= NumScalarRegs) {
				return Fail("typed shader contains an invalid user-data register");
			}
			inputs.user_data[index] = true;
			break;
		}
		case ValueOpcode::GetDispatchThreadExtent:
			info.uses_dispatch_threads |= inst.HasUses();
			break;
		case ValueOpcode::ReadConst: info.uses_flattened_srt = info.uses_read_const = true; break;
		case ValueOpcode::BitwiseXor32: info.has_bitwise_xor = true; break;
		case ValueOpcode::StoreCompletion: info.subgroup_barrier = true; break;
		case ValueOpcode::DataCacheInvalidate: info.coherent_buffers = true; break;
		case ValueOpcode::BvhIntersect: info.bvh = true; break;
		case ValueOpcode::Bvh8Intersect: info.bvh8 = true; break;
		case ValueOpcode::BvhStack: info.bvh_stack = true; break;
		case ValueOpcode::SharedAtomicIAdd32:
		case ValueOpcode::SharedAtomicISub32: info.ordered_lds_atomics |= inst.HasUses(); break;
		case ValueOpcode::ConditionRef: {
			// Upstream da1950188 votes (GroupNonUniformVote); our wave-pair and lane-share paths still ballot the
			// condition, so both capabilities stay declared as before the merge.
			const bool vector = inst.Flags<CFG::BranchCondition>() != CFG::BranchCondition::ScalarInstruction;
			info.subgroup_vote |= vector;
			info.subgroup_ballot |= vector;
			break;
		}
		case ValueOpcode::Ballot: info.subgroup_ballot = true; break;
		case ValueOpcode::LiveMask: info.subgroup_ballot = info.helper_invocation = true; break;
		case ValueOpcode::SubgroupUMinU32:
		case ValueOpcode::SubgroupUMaxU32:
		case ValueOpcode::SubgroupOrU32:
		case ValueOpcode::WaterfallRecord0Census: info.subgroup_arithmetic = true; break; // (the census: IAdd reduce, elect)
		case ValueOpcode::DppMoveU32:
		case ValueOpcode::ReadFirstLane:
		case ValueOpcode::ReadLane: {
			info.subgroup_ballot  = true;
			info.subgroup_shuffle = true;
			if (inst.GetOpcode() == ValueOpcode::DppMoveU32) {
				info.subgroup_local_invocation_id = true;
			}
			break;
		}
		case ValueOpcode::DppUpdateU32:
		case ValueOpcode::WriteLane: {
			info.subgroup_ballot              = true;
			info.subgroup_local_invocation_id = true;
			break;
		}
		case ValueOpcode::SwizzleU32:
			info.uses_swizzle = true;
			[[fallthrough]];
		case ValueOpcode::Permlane16U32:
		case ValueOpcode::PermuteU32:
		case ValueOpcode::BpermuteU32: {
			info.subgroup_ballot              = true;
			info.subgroup_shuffle             = true;
			info.subgroup_local_invocation_id = true;
			break;
		}
		case ValueOpcode::LaneId:
			if (program.stage == ShaderType::TessellationControl) {
				inputs.AddBuiltin(StageInputKind::InvocationId);
			} else {
				info.subgroup_local_invocation_id = true;
			}
			break;
		case ValueOpcode::ImageQueryLod: info.compute_derivatives = true; break;
		case ValueOpcode::ImageGatherRaw:
			info.image_gather_extended = true;
			break;
		default: break;
	}
}

} // namespace

void CollectShaderInfo(Program& program, ShaderStageInputInfo input_info) {
	if (!program.resource_tracking_complete || program.shader_info_complete) {
		return Fail(!program.resource_tracking_complete ? "shader resources were not tracked"
		                                                : "shader info already collected");
	}
	ValidateOptions(program, input_info);
	auto& info = program.info;
	info.inputs.clear();
	info.outputs.clear();
	info.user_data_registers.clear();
	for (auto& buffer: info.buffers) buffer.live = false;
	info.has_bitwise_xor = info.uses_lds = info.uses_gds = info.uses_flattened_srt = info.uses_read_const =
	    info.uses_dispatch_threads = info.uses_swizzle = false;
	info.bvh = info.bvh8 = info.bvh_stack = info.ordered_lds_atomics = info.subgroup_ballot = info.subgroup_vote =
	    info.subgroup_barrier = info.subgroup_shuffle = info.subgroup_arithmetic = info.helper_invocation =
	    info.subgroup_local_invocation_id = info.compute_derivatives = info.image_gather_extended =
	    info.function_lds = info.function_scratch = info.pixel_valid_mask = info.buffer_int64_atomics =
	    info.buffer_u8 = info.buffer_u16 = info.shared_int64_atomics = info.coherent_buffers = info.float64 = false;
	info.buffer_writes = info.coherent_narrow = false;
	program.exact_per_vertex_mask = 0u;
	InputUsage inputs;
	for (const auto* block: program.blocks) {
		for (const auto& inst: *block) {
			Visit(program, input_info, inputs, inst);
		}
	}
	for (uint32_t index = 0; index < inputs.user_data.size(); index++) {
		if (inputs.user_data[index]) info.user_data_registers.push_back(index);
	}
	const auto uses_mapping = [](const auto& resource) {
		return resource.indirect_root != UINT32_MAX;
	};
	// A GPU-selected sampler reads its key/ordinal mapping from the flattened SRT as well (LoadInstructionSampler).
	info.uses_flattened_srt |= std::ranges::any_of(info.buffers, uses_mapping) ||
	                           std::ranges::any_of(info.images, uses_mapping) ||
	                           std::ranges::any_of(info.samplers, uses_mapping);
	info.uses_image_heap = std::ranges::any_of(info.images, &ImageResource::heap);
	switch (program.stage) {
		case ShaderType::Vertex:
		case ShaderType::Local: CollectVertexInputs(input_info.vertex, info, inputs.components); break;
		case ShaderType::TessellationControl:
		case ShaderType::TessellationEvaluation:
		case ShaderType::Mesh: break;
		case ShaderType::Pixel:
			CollectExactPerVertexPixelInputs(program, input_info.pixel, inputs.per_vertex);
			CollectPixelInputs(input_info.pixel, info, inputs.per_vertex, inputs.components);
			// The ObjPrimID write: the slot the hardware writes VGT_OBJECT_ID (+ the primitive index) to; the guest
			// pixel shader does not export it.
			if (input_info.pixel->HasObjprimOutput()) {
				if (std::ranges::any_of(info.outputs, [&](const StageOutput& output) {
					    return output.kind == StageOutputKind::Mrt &&
					           output.location == input_info.pixel->objprim_slot;
				    })) {
					return Fail("ObjPrimID slot is also an exported MRT");
				}
				AddOutput(info, StageOutputKind::ObjPrimId, 0, input_info.pixel->objprim_slot, "out_objprim_id");
				if (input_info.pixel->objprim_add_prim_id) {
					AddInput(info, StageInputKind::PrimitiveId, 0, 1, "gl_PrimitiveID");
				}
			}
			break;
		case ShaderType::Compute: CollectComputeInputs(input_info.compute, info); break;
		default: return Fail("unsupported shader stage for info collection");
	}
	for (uint32_t i = 0; i < inputs.builtin_count; i++) {
		AddBuiltinInput(info, inputs.builtins[i]);
	}
	program.shader_info_complete = true;
}

} // namespace Libs::Graphics::ShaderRecompiler::IR
