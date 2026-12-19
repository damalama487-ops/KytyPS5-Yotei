#include "graphics/shader/recompiler/backend/spirv/SpirvBuilder.h"

#include "common/assert.h"

#include <algorithm>
#include <cstring>
#include <unordered_set>

namespace Libs::Graphics::ShaderRecompiler::Spirv {

static constexpr size_t InitialSpirvSectionReserve         = 4096;
static constexpr size_t InitialSpirvFunctionSectionReserve = 32768;

static void AppendInstructionWords(std::vector<uint32_t>& section, const uint32_t* words,
                                   size_t words_num) {
	if (words_num == 0) {
		return;
	}
	const uint32_t opcode     = words[0];
	const auto     word_count = static_cast<uint32_t>(words_num);
	section.push_back((word_count << spv::WordCountShift) | opcode);
	section.insert(section.end(), words + 1, words + words_num);
}

Builder::Builder(uint32_t version): m_version(version) {
	m_debug.reserve(InitialSpirvSectionReserve);
	m_annotations.reserve(InitialSpirvSectionReserve);
	m_declarations.reserve(InitialSpirvSectionReserve);
	m_functions.reserve(InitialSpirvFunctionSectionReserve);
}

uint32_t Builder::AllocateId() {
	return m_next_id++;
}

void Builder::RequireVersion(uint32_t version) {
	m_version = std::max(m_version, version);
}

void Builder::RequireCapability(spv::Capability capability) {
	if (m_required_capabilities.insert(capability).second) {
		AppendInstruction(m_capabilities, spv::OpCapability, capability);
	}
}

void Builder::RequireExtension(const char* name) {
	if (m_required_extensions.emplace(name).second) {
		std::vector<uint32_t> operands;
		AppendString(operands, name);
		AppendInstruction(m_extensions, spv::OpExtension, operands);
	}
}

uint32_t Builder::Import(const char* name) {
	if (const auto it = m_import_ids.find(name); it != m_import_ids.end()) {
		return it->second;
	}
	const auto id = AllocateId();
	m_import_ids.emplace(name, id);
	std::vector<uint32_t> operands = {id};
	AppendString(operands, name);
	AppendInstruction(m_ext_inst_imports, spv::OpExtInstImport, operands);
	return id;
}

uint32_t Builder::DeclareType(spv::Op opcode, std::vector<uint32_t> key) {
	if (const auto it = m_declaration_ids.find(key); it != m_declaration_ids.end()) {
		return it->second;
	}
	const auto id = AllocateId();
	AppendInstruction(m_declarations, opcode, id, std::span<const uint32_t>(key).subspan(2));
	m_declaration_ids.emplace(std::move(key), id);
	return id;
}

uint32_t Builder::DeclareDecoratedType(spv::Op opcode, std::vector<uint32_t> key,
                                       std::initializer_list<TypeAnnotation> annotations) {
	if (annotations.size() == 0) {
		return DeclareType(opcode, std::move(key));
	}
	const auto operand_count = key[1];
	key.push_back(static_cast<uint32_t>(annotations.size()));
	for (const auto& annotation: annotations) {
		AppendOperand(key, annotation.opcode);
		key.push_back(static_cast<uint32_t>(annotation.operands.size()));
		key.insert(key.end(), annotation.operands.begin(), annotation.operands.end());
	}
	if (const auto it = m_declaration_ids.find(key); it != m_declaration_ids.end()) {
		return it->second;
	}
	const auto id = AllocateId();
	AppendInstruction(m_declarations, opcode, id,
	                  std::span<const uint32_t>(key).subspan(2, operand_count));
	m_declaration_ids.emplace(std::move(key), id);
	for (const auto& annotation: annotations) {
		AppendInstruction(m_annotations, annotation.opcode, id, annotation.operands);
	}
	return id;
}

uint32_t Builder::DeclareConstant(spv::Op opcode, std::vector<uint32_t> key) {
	if (const auto it = m_declaration_ids.find(key); it != m_declaration_ids.end()) {
		return it->second;
	}
	const auto id = AllocateId();
	AppendInstruction(m_declarations, opcode, key[1], id,
	                  std::span<const uint32_t>(key).subspan(2));
	if (opcode == spv::OpConstant && key.size() == 3u) m_constant_words.emplace(id, key[2]);
	m_declaration_ids.emplace(std::move(key), id);
	return id;
}

uint32_t Builder::DefineGlobalVariable(uint32_t pointer_type, spv::StorageClass storage_class) {
	const auto id = AllocateId();
	DefineGlobalVariable(id, pointer_type, storage_class);
	return id;
}

void Builder::DefineGlobalVariable(uint32_t id, uint32_t pointer_type,
                                   spv::StorageClass storage_class) {
	AppendInstruction(m_declarations, spv::OpVariable, pointer_type, id, storage_class);
}

uint32_t Builder::DefineGlobalVariable(uint32_t pointer_type, spv::StorageClass storage_class, uint32_t initializer) {
	const auto id = AllocateId();
	AppendInstruction(m_declarations, spv::OpVariable, pointer_type, id, storage_class, initializer);
	return id;
}

void Builder::AppendString(std::vector<uint32_t>& words, const char* text) {
	const auto len        = text != nullptr ? std::strlen(text) : 0;
	const auto word_count = (len + 1u + 3u) / 4u;
	for (size_t i = 0; i < word_count; i++) {
		uint32_t word = 0;
		for (size_t byte = 0; byte < 4; byte++) {
			const auto index = i * 4u + byte;
			if (index < len) {
				word |= static_cast<uint32_t>(static_cast<unsigned char>(text[index]))
				        << (byte * 8u);
			}
		}
		words.push_back(word);
	}
}

void Builder::AddMemoryModel(spv::AddressingModel addressing_model, spv::MemoryModel memory_model) {
	AppendInstruction(m_memory_model, spv::OpMemoryModel, addressing_model, memory_model);
}

void Builder::AddEntryPoint(spv::ExecutionModel execution_model, uint32_t entry_point,
                            const char* name, const std::vector<uint32_t>& interfaces) {
	std::vector<uint32_t> operands;
	AppendOperands(operands, execution_model, entry_point);
	AppendString(operands, name);
	operands.insert(operands.end(), interfaces.begin(), interfaces.end());
	if (m_version >= 0x00010400u) {
		for (size_t offset = 0; offset < m_declarations.size();) {
			const auto count = m_declarations[offset] >> spv::WordCountShift;
			if ((m_declarations[offset] & spv::OpCodeMask) == spv::OpVariable) {
				const auto id = m_declarations[offset + 2u];
				if (std::find(interfaces.begin(), interfaces.end(), id) == interfaces.end()) {
					operands.push_back(id);
				}
			}
			offset += count;
		}
	}
	AppendInstruction(m_entry_points, spv::OpEntryPoint, operands);
}

uint32_t Builder::AddString(const char* text) {
	const auto id = AllocateId();
	std::vector<uint32_t> operands = {id};
	AppendString(operands, text);
	AppendInstruction(m_debug, spv::OpString, operands);
	return id;
}

void Builder::AddName(uint32_t target, const char* name) {
	if (!m_emit_names) {
		return;
	}
	std::vector<uint32_t> operands = {target};
	AppendString(operands, name);
	AppendInstruction(m_debug, spv::OpName, operands);
}

void Builder::AddFunction(std::span<const uint32_t> words) {
	AppendInstructionWords(m_functions, words.data(), words.size());
}

void Builder::InsertRawFunctionWords(size_t offset, std::span<const uint32_t> raw_words) {
	if (raw_words.empty()) {
		return;
	}
	EXIT_IF(offset > m_functions.size() || m_unpatched_phi_incomings != 0);
	m_functions.insert(m_functions.begin() + static_cast<std::vector<uint32_t>::difference_type>(offset),
	                   raw_words.begin(), raw_words.end());
}

DeferredPhi Builder::AddDeferredPhi(uint32_t type, uint32_t result, size_t incoming_count) {
	const DeferredPhi phi {m_functions.size()};
	const auto word_count = static_cast<uint32_t>(3u + incoming_count * 2u);
	m_functions.push_back((word_count << spv::WordCountShift) | spv::OpPhi);
	m_functions.push_back(type);
	m_functions.push_back(result);
	m_functions.resize(m_functions.size() + incoming_count * 2u);
	m_unpatched_phi_incomings += incoming_count;
	return phi;
}

void Builder::PatchDeferredPhi(DeferredPhi phi, size_t incoming, uint32_t value, uint32_t parent) {
	const auto incoming_count =
	    ((m_functions.at(phi.word_offset) >> spv::WordCountShift) - 3u) / 2u;
	EXIT_IF(incoming >= incoming_count || value == 0 || parent == 0);
	const auto value_word  = phi.word_offset + 3u + incoming * 2u;
	const auto parent_word = value_word + 1u;
	EXIT_IF(m_functions.at(value_word) != 0 || m_functions.at(parent_word) != 0);
	m_functions[value_word]  = value;
	m_functions[parent_word] = parent;
	m_unpatched_phi_incomings--;
}

std::vector<uint32_t> Builder::Build() const {
	EXIT_IF(m_unpatched_phi_incomings != 0);

	std::vector<uint32_t> module;
	module.reserve(5u + m_capabilities.size() + m_extensions.size() + m_ext_inst_imports.size() +
	               m_memory_model.size() + m_entry_points.size() + m_execution_modes.size() +
	               m_debug.size() + m_annotations.size() + m_declarations.size() +
	               m_functions.size());

	module.push_back(spv::MagicNumber);
	module.push_back(m_version);
	module.push_back(0u);
	module.push_back(m_next_id);
	module.push_back(0u);

	module.insert(module.end(), m_capabilities.begin(), m_capabilities.end());
	module.insert(module.end(), m_extensions.begin(), m_extensions.end());
	module.insert(module.end(), m_ext_inst_imports.begin(), m_ext_inst_imports.end());
	module.insert(module.end(), m_memory_model.begin(), m_memory_model.end());
	module.insert(module.end(), m_entry_points.begin(), m_entry_points.end());
	module.insert(module.end(), m_execution_modes.begin(), m_execution_modes.end());
	module.insert(module.end(), m_debug.begin(), m_debug.end());
	module.insert(module.end(), m_annotations.begin(), m_annotations.end());
	module.insert(module.end(), m_declarations.begin(), m_declarations.end());
	module.insert(module.end(), m_functions.begin(), m_functions.end());

	return module;
}

namespace {

struct BlockCseKey {
	uint32_t              opcode = 0;
	uint32_t              result_type = 0;
	std::vector<uint32_t> operands;

	bool operator==(const BlockCseKey& other) const = default;
};

struct BlockCseKeyHash {
	size_t operator()(const BlockCseKey& key) const noexcept {
		size_t h = std::hash<uint32_t>{}(key.opcode);
		h ^= std::hash<uint32_t>{}(key.result_type) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
		for (const uint32_t w: key.operands) {
			h ^= std::hash<uint32_t>{}(w) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
		}
		return h;
	}
};

bool IsCommutativeCseOp(spv::Op op) {
	switch (op) {
	case spv::OpIAdd:
	case spv::OpIMul:
	case spv::OpBitwiseOr:
	case spv::OpBitwiseXor:
	case spv::OpBitwiseAnd:
	case spv::OpIEqual:
	case spv::OpINotEqual:
	case spv::OpFAdd:
	case spv::OpFMul:
	case spv::OpFOrdEqual:
	case spv::OpFUnordEqual:
	case spv::OpFOrdNotEqual:
	case spv::OpFUnordNotEqual:
	case spv::OpLogicalEqual:
	case spv::OpLogicalNotEqual:
	case spv::OpLogicalOr:
	case spv::OpLogicalAnd:
		return true;
	default:
		return false;
	}
}

bool IsPureBlockCseOp(spv::Op op, bool& is_access_chain, bool& has_literals_after_first) {
	is_access_chain          = false;
	has_literals_after_first = false;
	switch (op) {
	case spv::OpAccessChain:
		is_access_chain = true;
		return true;
	case spv::OpCompositeExtract:
	case spv::OpCompositeInsert:
	case spv::OpVectorShuffle:
		has_literals_after_first = true;
		return true;
	case spv::OpIAdd:
	case spv::OpISub:
	case spv::OpIMul:
	case spv::OpUDiv:
	case spv::OpSDiv:
	case spv::OpUMod:
	case spv::OpSRem:
	case spv::OpSMod:
	case spv::OpShiftRightLogical:
	case spv::OpShiftRightArithmetic:
	case spv::OpShiftLeftLogical:
	case spv::OpBitwiseOr:
	case spv::OpBitwiseXor:
	case spv::OpBitwiseAnd:
	case spv::OpNot:
	case spv::OpBitFieldInsert:
	case spv::OpBitFieldSExtract:
	case spv::OpBitFieldUExtract:
	case spv::OpBitReverse:
	case spv::OpBitCount:
	case spv::OpSNegate:
	case spv::OpFNegate:
	case spv::OpFAdd:
	case spv::OpFSub:
	case spv::OpFMul:
	case spv::OpFDiv:
	case spv::OpFRem:
	case spv::OpFMod:
	case spv::OpIEqual:
	case spv::OpINotEqual:
	case spv::OpUGreaterThan:
	case spv::OpSGreaterThan:
	case spv::OpUGreaterThanEqual:
	case spv::OpSGreaterThanEqual:
	case spv::OpULessThan:
	case spv::OpSLessThan:
	case spv::OpULessThanEqual:
	case spv::OpSLessThanEqual:
	case spv::OpFOrdEqual:
	case spv::OpFUnordEqual:
	case spv::OpFOrdNotEqual:
	case spv::OpFUnordNotEqual:
	case spv::OpFOrdLessThan:
	case spv::OpFUnordLessThan:
	case spv::OpFOrdGreaterThan:
	case spv::OpFUnordGreaterThan:
	case spv::OpFOrdLessThanEqual:
	case spv::OpFUnordLessThanEqual:
	case spv::OpFOrdGreaterThanEqual:
	case spv::OpFUnordGreaterThanEqual:
	case spv::OpLogicalEqual:
	case spv::OpLogicalNotEqual:
	case spv::OpLogicalOr:
	case spv::OpLogicalAnd:
	case spv::OpLogicalNot:
	case spv::OpSelect:
	case spv::OpBitcast:
	case spv::OpConvertFToU:
	case spv::OpConvertFToS:
	case spv::OpConvertSToF:
	case spv::OpConvertUToF:
	case spv::OpUConvert:
	case spv::OpSConvert:
	case spv::OpFConvert:
	case spv::OpCompositeConstruct:
	case spv::OpVectorExtractDynamic:
	case spv::OpVectorInsertDynamic:
	case spv::OpAny:
	case spv::OpAll:
	case spv::OpIsNan:
	case spv::OpIsInf:
		return true;
	default:
		return false;
	}
}

uint32_t ResolveCseReplacement(const std::unordered_map<uint32_t, uint32_t>& replace_map, uint32_t id) {
	while (true) {
		const auto it = replace_map.find(id);
		if (it == replace_map.end() || it->second == id) {
			return id;
		}
		id = it->second;
	}
}

bool RewriteInstructionOperands(spv::Op opcode, uint32_t* inst_words, uint32_t wc,
                                const std::unordered_map<uint32_t, uint32_t>& replace_map) {
	const auto rewrite_word = [&](uint32_t idx) {
		if (idx < wc) {
			inst_words[idx] = ResolveCseReplacement(replace_map, inst_words[idx]);
		}
	};

	switch (opcode) {
	// Control / declarations / literals only: never rewrite.
	case spv::OpNop:
	case spv::OpFunction:
	case spv::OpFunctionParameter:
	case spv::OpFunctionEnd:
	case spv::OpLabel:
	case spv::OpBranch:
	case spv::OpReturn:
	case spv::OpKill:
	case spv::OpLoopMerge:
	case spv::OpSelectionMerge:
	case spv::OpLine:
	case spv::OpUndef:
		return true;

	case spv::OpBranchConditional:
	case spv::OpSwitch:
		// Only condition / selector ID at word 1; labels and branch weights / case literals are untouched.
		rewrite_word(1u);
		return true;

	case spv::OpVariable:
		// [op, res_type, res_id, storage_class, optional initializer_id]
		if (wc >= 5u) rewrite_word(4u);
		return true;

	case spv::OpLoad:
		// [op, res_type, res_id, ptr_id, optional MemoryAccess...]
		rewrite_word(3u);
		return true;

	case spv::OpStore:
		// [op, ptr_id, obj_id, optional MemoryAccess...]
		rewrite_word(1u);
		rewrite_word(2u);
		return true;

	case spv::OpArrayLength:
		// [op, res_type, res_id, struct_ptr_id, member_literal]
		rewrite_word(3u);
		return true;

	case spv::OpCompositeExtract:
		// [op, res_type, res_id, composite_id, literal_indices...]
		rewrite_word(3u);
		return true;

	case spv::OpCompositeInsert:
	case spv::OpVectorShuffle:
		// [op, res_type, res_id, obj_or_v1_id, comp_or_v2_id, literal_indices...]
		rewrite_word(3u);
		rewrite_word(4u);
		return true;

	case spv::OpExtInst:
		// [op, res_type, res_id, set_id, inst_literal, arg_ids...]
		rewrite_word(3u);
		for (uint32_t k = 5u; k < wc; k++) rewrite_word(k);
		return true;

	case spv::OpPhi:
		// [op, res_type, res_id, val0, blk0, val1, blk1, ...]
		for (uint32_t k = 3u; k + 1u < wc; k += 2u) rewrite_word(k);
		return true;

	case spv::OpImageFetch:
	case spv::OpImageRead:
	case spv::OpImageSampleImplicitLod:
	case spv::OpImageSampleExplicitLod:
		// [op, res_type, res_id, img/sampled, coord, optional ImageOperands mask, operand IDs...]
		rewrite_word(3u);
		rewrite_word(4u);
		for (uint32_t k = 6u; k < wc; k++) rewrite_word(k);
		return true;

	case spv::OpImageSampleDrefImplicitLod:
	case spv::OpImageSampleDrefExplicitLod:
	case spv::OpImageGather:
	case spv::OpImageDrefGather:
		// [op, res_type, res_id, sampled, coord, dref/comp, optional ImageOperands mask, operand IDs...]
		rewrite_word(3u);
		rewrite_word(4u);
		rewrite_word(5u);
		for (uint32_t k = 7u; k < wc; k++) rewrite_word(k);
		return true;

	case spv::OpImageWrite:
		// [op, image, coord, texel, optional ImageOperands mask, operand IDs...]
		rewrite_word(1u);
		rewrite_word(2u);
		rewrite_word(3u);
		for (uint32_t k = 5u; k < wc; k++) rewrite_word(k);
		return true;

	// Subgroup ops with literal GroupOperation at word 4:
	case spv::OpGroupNonUniformIAdd:
	case spv::OpGroupNonUniformFAdd:
	case spv::OpGroupNonUniformIMul:
	case spv::OpGroupNonUniformFMul:
	case spv::OpGroupNonUniformSMin:
	case spv::OpGroupNonUniformUMin:
	case spv::OpGroupNonUniformFMin:
	case spv::OpGroupNonUniformSMax:
	case spv::OpGroupNonUniformUMax:
	case spv::OpGroupNonUniformFMax:
	case spv::OpGroupNonUniformBitwiseAnd:
	case spv::OpGroupNonUniformBitwiseOr:
	case spv::OpGroupNonUniformBitwiseXor:
	case spv::OpGroupNonUniformLogicalAnd:
	case spv::OpGroupNonUniformLogicalOr:
	case spv::OpGroupNonUniformLogicalXor:
	case spv::OpGroupNonUniformBallotBitCount:
		rewrite_word(3u); // Execution scope
		for (uint32_t k = 5u; k < wc; k++) rewrite_word(k); // Value (and optional ClusterSize)
		return true;

	// Void instructions whose operands (starting at word 1) are all IDs:
	case spv::OpReturnValue:
	case spv::OpAtomicStore:
	case spv::OpControlBarrier:
	case spv::OpMemoryBarrier:
	case spv::OpSetMeshOutputsEXT:
		for (uint32_t k = 1u; k < wc; k++) rewrite_word(k);
		return true;

	// ResultType + ResultId instructions whose operands (starting at word 3) are all IDs:
	case spv::OpAccessChain:
	case spv::OpFunctionCall:
	case spv::OpCopyObject:
	case spv::OpConvertUToPtr:
	case spv::OpReadClockKHR:
	case spv::OpImageTexelPointer:
	case spv::OpSampledImage:
	case spv::OpImageQuerySizeLod:
	case spv::OpImageQuerySize:
	case spv::OpImageQueryLod:
	case spv::OpImageQueryLevels:
	case spv::OpDot:
	case spv::OpSMulExtended:
	case spv::OpUMulExtended:
	case spv::OpAtomicLoad:
	case spv::OpAtomicExchange:
	case spv::OpAtomicCompareExchange:
	case spv::OpAtomicIAdd:
	case spv::OpAtomicISub:
	case spv::OpAtomicSMin:
	case spv::OpAtomicUMin:
	case spv::OpAtomicSMax:
	case spv::OpAtomicUMax:
	case spv::OpAtomicAnd:
	case spv::OpAtomicOr:
	case spv::OpAtomicXor:
	case spv::OpGroupNonUniformElect:
	case spv::OpGroupNonUniformAll:
	case spv::OpGroupNonUniformAny:
	case spv::OpGroupNonUniformAllEqual:
	case spv::OpGroupNonUniformBallot:
	case spv::OpGroupNonUniformShuffle:
	case spv::OpGroupNonUniformBroadcast:
	case spv::OpGroupNonUniformBroadcastFirst:
	case spv::OpConvertPtrToU:
	case spv::OpDPdx:
	case spv::OpDPdy:
	case spv::OpIAdd:
	case spv::OpISub:
	case spv::OpIMul:
	case spv::OpUDiv:
	case spv::OpSDiv:
	case spv::OpUMod:
	case spv::OpSRem:
	case spv::OpSMod:
	case spv::OpShiftRightLogical:
	case spv::OpShiftRightArithmetic:
	case spv::OpShiftLeftLogical:
	case spv::OpBitwiseOr:
	case spv::OpBitwiseXor:
	case spv::OpBitwiseAnd:
	case spv::OpNot:
	case spv::OpBitFieldInsert:
	case spv::OpBitFieldSExtract:
	case spv::OpBitFieldUExtract:
	case spv::OpBitReverse:
	case spv::OpBitCount:
	case spv::OpSNegate:
	case spv::OpFNegate:
	case spv::OpFAdd:
	case spv::OpFSub:
	case spv::OpFMul:
	case spv::OpFDiv:
	case spv::OpFRem:
	case spv::OpFMod:
	case spv::OpIEqual:
	case spv::OpINotEqual:
	case spv::OpUGreaterThan:
	case spv::OpSGreaterThan:
	case spv::OpUGreaterThanEqual:
	case spv::OpSGreaterThanEqual:
	case spv::OpULessThan:
	case spv::OpSLessThan:
	case spv::OpULessThanEqual:
	case spv::OpSLessThanEqual:
	case spv::OpFOrdEqual:
	case spv::OpFUnordEqual:
	case spv::OpFOrdNotEqual:
	case spv::OpFUnordNotEqual:
	case spv::OpFOrdLessThan:
	case spv::OpFUnordLessThan:
	case spv::OpFOrdGreaterThan:
	case spv::OpFUnordGreaterThan:
	case spv::OpFOrdLessThanEqual:
	case spv::OpFUnordLessThanEqual:
	case spv::OpFOrdGreaterThanEqual:
	case spv::OpFUnordGreaterThanEqual:
	case spv::OpLogicalEqual:
	case spv::OpLogicalNotEqual:
	case spv::OpLogicalOr:
	case spv::OpLogicalAnd:
	case spv::OpLogicalNot:
	case spv::OpSelect:
	case spv::OpBitcast:
	case spv::OpConvertFToU:
	case spv::OpConvertFToS:
	case spv::OpConvertSToF:
	case spv::OpConvertUToF:
	case spv::OpUConvert:
	case spv::OpSConvert:
	case spv::OpFConvert:
	case spv::OpCompositeConstruct:
	case spv::OpVectorExtractDynamic:
	case spv::OpVectorInsertDynamic:
	case spv::OpAny:
	case spv::OpAll:
	case spv::OpIsNan:
	case spv::OpIsInf:
		for (uint32_t k = 3u; k < wc; k++) rewrite_word(k);
		return true;

	default:
		// Fail-safe for any future opcode: caller protects all words of unrecognized opcodes.
		return false;
	}
}

} // namespace

void Builder::RunBlockCse() {
	if (m_functions.empty()) {
		return;
	}

	std::unordered_set<uint32_t> protected_ids;
	for (size_t i = 0; i < m_annotations.size();) {
		const uint32_t wc = m_annotations[i] >> spv::WordCountShift;
		if (wc == 0 || i + wc > m_annotations.size()) break;
		if (wc >= 2u) {
			protected_ids.insert(m_annotations[i + 1u]);
		}
		i += wc;
	}
	for (size_t i = 0; i < m_debug.size();) {
		const uint32_t wc = m_debug[i] >> spv::WordCountShift;
		if (wc == 0 || i + wc > m_debug.size()) break;
		const auto op = static_cast<spv::Op>(m_debug[i] & spv::OpCodeMask);
		if ((op == spv::OpName || op == spv::OpMemberName) && wc >= 2u) {
			protected_ids.insert(m_debug[i + 1u]);
		}
		i += wc;
	}

	std::unordered_map<uint32_t, spv::StorageClass> ptr_storage_class;
	for (size_t i = 0; i < m_declarations.size();) {
		const uint32_t wc = m_declarations[i] >> spv::WordCountShift;
		if (wc == 0 || i + wc > m_declarations.size()) break;
		const auto op = static_cast<spv::Op>(m_declarations[i] & spv::OpCodeMask);
		if (op == spv::OpTypePointer && wc >= 4u) {
			ptr_storage_class.emplace(m_declarations[i + 1u],
			                          static_cast<spv::StorageClass>(m_declarations[i + 2u]));
		}
		i += wc;
	}

	// Pre-pass: protect all operand words of any opcode not explicitly handled by RewriteInstructionOperands,
	// so CSE can never delete an ID referenced by an unrecognized instruction.
	const std::unordered_map<uint32_t, uint32_t> empty_map;
	for (size_t i = 0; i < m_functions.size();) {
		const uint32_t wc = m_functions[i] >> spv::WordCountShift;
		if (wc == 0 || i + wc > m_functions.size()) break;
		const auto op = static_cast<spv::Op>(m_functions[i] & spv::OpCodeMask);
		if (!RewriteInstructionOperands(op, nullptr, 0u, empty_map)) {
			for (uint32_t k = 1u; k < wc; k++) {
				protected_ids.insert(m_functions[i + k]);
			}
		}
		i += wc;
	}

	std::vector<uint32_t> new_functions;
	new_functions.reserve(m_functions.size());

	std::unordered_map<uint32_t, uint32_t>                     replace_map;
	std::unordered_map<BlockCseKey, uint32_t, BlockCseKeyHash> expr_table;
	size_t                                                     func_start_in_new = 0;

	const auto finish_function_rewrite = [&]() {
		if (replace_map.empty()) return;
		// Second pass over the emitted function to rewrite forward references (e.g. loop-header OpPhi back-edges).
		for (size_t pos = func_start_in_new; pos < new_functions.size();) {
			const uint32_t fwc = new_functions[pos] >> spv::WordCountShift;
			if (fwc == 0 || pos + fwc > new_functions.size()) break;
			const auto fop = static_cast<spv::Op>(new_functions[pos] & spv::OpCodeMask);
			RewriteInstructionOperands(fop, new_functions.data() + pos, fwc, replace_map);
			pos += fwc;
		}
	};

	for (size_t i = 0; i < m_functions.size();) {
		const uint32_t wc = m_functions[i] >> spv::WordCountShift;
		if (wc == 0 || i + wc > m_functions.size()) {
			new_functions.insert(new_functions.end(), m_functions.begin() + i, m_functions.end());
			break;
		}
		const auto op = static_cast<spv::Op>(m_functions[i] & spv::OpCodeMask);

		std::vector<uint32_t> inst(m_functions.begin() + i, m_functions.begin() + i + wc);
		if (!replace_map.empty()) {
			RewriteInstructionOperands(op, inst.data(), wc, replace_map);
		}

		if (op == spv::OpFunction) {
			expr_table.clear();
			replace_map.clear();
			func_start_in_new = new_functions.size();
			new_functions.insert(new_functions.end(), inst.begin(), inst.end());
			i += wc;
			continue;
		}
		if (op == spv::OpFunctionEnd) {
			finish_function_rewrite();
			expr_table.clear();
			replace_map.clear();
			new_functions.insert(new_functions.end(), inst.begin(), inst.end());
			i += wc;
			continue;
		}
		if (op == spv::OpLabel) {
			expr_table.clear();
			new_functions.insert(new_functions.end(), inst.begin(), inst.end());
			i += wc;
			continue;
		}

		bool is_access_chain          = false;
		bool has_literals_after_first = false;
		bool eligible = wc >= 4u && IsPureBlockCseOp(op, is_access_chain, has_literals_after_first);
		if (eligible && is_access_chain) {
			const auto sc_it = ptr_storage_class.find(inst[1u]);
			if (sc_it == ptr_storage_class.end() ||
			    (sc_it->second != spv::StorageClassStorageBuffer &&
			     sc_it->second != spv::StorageClassUniform)) {
				eligible = false;
			}
		}

		if (eligible) {
			const uint32_t res_type = inst[1u];
			const uint32_t res_id   = inst[2u];
			if (!protected_ids.contains(res_id)) {
				BlockCseKey key;
				key.opcode      = static_cast<uint32_t>(op);
				key.result_type = res_type;
				key.operands.assign(inst.begin() + 3u, inst.end());
				if (!has_literals_after_first && key.operands.size() == 2u &&
				    IsCommutativeCseOp(op) && key.operands[0] > key.operands[1]) {
					std::swap(key.operands[0], key.operands[1]);
				}
				if (const auto hit = expr_table.find(key); hit != expr_table.end()) {
					replace_map[res_id] = hit->second;
					i += wc;
					continue;
				}
				expr_table.emplace(std::move(key), res_id);
			}
		}

		new_functions.insert(new_functions.end(), inst.begin(), inst.end());
		i += wc;
	}

	m_functions.swap(new_functions);
}

} // namespace Libs::Graphics::ShaderRecompiler::Spirv
