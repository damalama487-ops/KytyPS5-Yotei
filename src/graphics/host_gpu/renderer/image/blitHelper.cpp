#include "graphics/host_gpu/gpuCheckpoints.h"
#include "graphics/host_gpu/renderer/image/blitHelper.h"

#include "common/assert.h"
#include "gpu_blit_shaders/gpu_blit_color_to_ms_depth_spv.h"
#include "gpu_blit_shaders/gpu_blit_fs_triangle_spv.h"
#include "gpu_blit_shaders/gpu_depth_to_r32_spv.h"
#include "gpu_blit_shaders/gpu_r32_to_depth_spv.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/renderer/image/image.h"
#include "graphics/host_gpu/renderer/renderTarget.h"

#include <algorithm>
#include <array>

namespace Libs::Graphics {

BlitHelper::BlitHelper(GraphicContext& graphics, CommandScheduler& scheduler)
    : m_graphics(graphics), m_scheduler(scheduler) {
	vk::DescriptorSetLayoutBinding texture_binding {};
	texture_binding.binding         = 0;
	texture_binding.descriptorType  = vk::DescriptorType::eSampledImage;
	texture_binding.descriptorCount = 1;
	texture_binding.stageFlags      = vk::ShaderStageFlagBits::eFragment;

	vk::DescriptorSetLayoutCreateInfo descriptor_info {};
	descriptor_info.flags        = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR;
	descriptor_info.bindingCount = 1;
	descriptor_info.pBindings    = &texture_binding;
	RequireVulkanSuccess(m_graphics.device.createDescriptorSetLayout(&descriptor_info, nullptr,
	                                                                 &m_descriptor_layout),
	                     "create BlitHelper descriptor layout");

	vk::PipelineLayoutCreateInfo layout_info {};
	layout_info.setLayoutCount = 1;
	layout_info.pSetLayouts    = &m_descriptor_layout;
	RequireVulkanSuccess(
	    m_graphics.device.createPipelineLayout(&layout_info, nullptr, &m_pipeline_layout),
	    "create BlitHelper pipeline layout");

	m_vertex_shader   = CompileSPV(GPU_BLIT_FS_TRIANGLE_SPV, m_graphics.device);
	m_fragment_shader = CompileSPV(GPU_BLIT_COLOR_TO_MS_DEPTH_SPV, m_graphics.device);
}

BlitHelper::~BlitHelper() {
	for (const auto& pipeline: m_pipelines) {
		m_graphics.device.destroyPipeline(pipeline.handle, nullptr);
	}
	for (const auto& pipeline: m_r2d_pipelines) {
		m_graphics.device.destroyPipeline(pipeline.handle, nullptr);
	}
	if (m_d2r_pipeline != nullptr) {
		m_graphics.device.destroyPipeline(m_d2r_pipeline, nullptr);
	}
	if (m_d2r_pipeline_layout != nullptr) {
		m_graphics.device.destroyPipelineLayout(m_d2r_pipeline_layout, nullptr);
	}
	if (m_d2r_descriptor_layout != nullptr) {
		m_graphics.device.destroyDescriptorSetLayout(m_d2r_descriptor_layout, nullptr);
	}
	if (m_r2d_fragment_shader != nullptr) {
		m_graphics.device.destroyShaderModule(m_r2d_fragment_shader, nullptr);
	}
	if (m_fragment_shader != nullptr) {
		m_graphics.device.destroyShaderModule(m_fragment_shader, nullptr);
	}
	if (m_vertex_shader != nullptr) {
		m_graphics.device.destroyShaderModule(m_vertex_shader, nullptr);
	}
	if (m_pipeline_layout != nullptr) {
		m_graphics.device.destroyPipelineLayout(m_pipeline_layout, nullptr);
	}
	if (m_descriptor_layout != nullptr) {
		m_graphics.device.destroyDescriptorSetLayout(m_descriptor_layout, nullptr);
	}
}

vk::Pipeline BlitHelper::GetPipeline(PipelineKey key) {
	const auto cached = std::ranges::find(m_pipelines, key, &Pipeline::key);
	if (cached != m_pipelines.end()) {
		return cached->handle;
	}

	const auto samples = vulkan_sample_count(key.samples);
	EXIT_IF(samples == vk::SampleCountFlagBits {} || key.format == vk::Format::eUndefined);

	std::array<vk::PipelineShaderStageCreateInfo, 2> stages {};
	stages[0].stage  = vk::ShaderStageFlagBits::eVertex;
	stages[0].module = m_vertex_shader;
	stages[0].pName  = "main";
	stages[1].stage  = vk::ShaderStageFlagBits::eFragment;
	stages[1].module = m_fragment_shader;
	stages[1].pName  = "main";

	vk::PipelineVertexInputStateCreateInfo vertex_input {};
	vk::PipelineInputAssemblyStateCreateInfo input_assembly {};
	input_assembly.topology = vk::PrimitiveTopology::eTriangleList;
	vk::PipelineViewportStateCreateInfo viewport {};
	viewport.viewportCount = 1;
	viewport.scissorCount  = 1;
	vk::PipelineRasterizationStateCreateInfo rasterization {};
	rasterization.lineWidth = 1.0f;
	vk::PipelineMultisampleStateCreateInfo multisample {};
	multisample.rasterizationSamples = samples;
	vk::PipelineDepthStencilStateCreateInfo depth {};
	depth.depthTestEnable  = VK_TRUE;
	depth.depthWriteEnable = VK_TRUE;
	depth.depthCompareOp   = vk::CompareOp::eAlways;
	vk::PipelineColorBlendStateCreateInfo color_blend {};
	const std::array dynamic_states {vk::DynamicState::eViewport, vk::DynamicState::eScissor};
	vk::PipelineDynamicStateCreateInfo dynamic {};
	dynamic.dynamicStateCount = static_cast<uint32_t>(dynamic_states.size());
	dynamic.pDynamicStates    = dynamic_states.data();

	vk::PipelineRenderingCreateInfo rendering {};
	rendering.depthAttachmentFormat = key.format;

	vk::GraphicsPipelineCreateInfo create {};
	create.pNext               = &rendering;
	create.stageCount          = static_cast<uint32_t>(stages.size());
	create.pStages             = stages.data();
	create.pVertexInputState   = &vertex_input;
	create.pInputAssemblyState = &input_assembly;
	create.pViewportState      = &viewport;
	create.pRasterizationState = &rasterization;
	create.pMultisampleState   = &multisample;
	create.pDepthStencilState  = &depth;
	create.pColorBlendState    = &color_blend;
	create.pDynamicState       = &dynamic;
	create.layout              = m_pipeline_layout;

	vk::Pipeline pipeline = nullptr;
	RequireVulkanSuccess(
	    m_graphics.device.createGraphicsPipelines(nullptr, 1, &create, nullptr, &pipeline),
	    "create color-to-MS-depth pipeline");
	m_pipelines.push_back({key, pipeline});
	return pipeline;
}

void BlitHelper::ReinterpretColorAsMsDepth(Image& source, Image& destination) {
	const auto& source_info      = source.info;
	const auto& destination_info = destination.info;
	EXIT_IF(DepthAspectTransferFormat(source_info.pixel_format) != vk::Format::eUndefined ||
	        DepthAspectTransferFormat(destination_info.pixel_format) == vk::Format::eUndefined ||
	        source_info.samples != 1 || destination_info.samples <= 1 ||
	        destination_info.samples > 4 || source.backing.image_type != vk::ImageType::e2D ||
	        destination.backing.image_type != vk::ImageType::e2D ||
	        source_info.extent.width != destination_info.extent.width ||
	        source_info.extent.height != destination_info.extent.height ||
	        source_info.extent.depth != 1 || destination_info.extent.depth != 1 ||
	        source.backing.image == nullptr || destination.backing.image == nullptr);
	m_scheduler.EndRendering();

	ImageViewInfo source_view_info {};
	source_view_info.format = source_info.pixel_format;
	source_view_info.type   = vk::ImageViewType::e2D;
	source_view_info.aspect = vk::ImageAspectFlagBits::eColor;
	source_view_info.usage  = vk::ImageUsageFlagBits::eSampled;
	const auto source_view  = source.FindView(source_view_info);

	ImageViewInfo destination_view_info {};
	destination_view_info.format = destination_info.pixel_format;
	destination_view_info.type   = vk::ImageViewType::e2D;
	destination_view_info.aspect = vk::ImageAspectFlagBits::eDepth;
	destination_view_info.usage  = vk::ImageUsageFlagBits::eDepthStencilAttachment;
	const auto destination_view  = destination.FindView(destination_view_info);

	auto& command_buffer = m_scheduler.Current();
	auto  command        = command_buffer.Handle();
	source.Transit(vk::ImageLayout::eShaderReadOnlyOptimal, vk::AccessFlagBits2::eShaderRead, {},
	               command);
	destination.Transit(ColorToMsDepthLayout, vk::AccessFlagBits2::eDepthStencilAttachmentWrite, {},
	                    command);

	vk::RenderingAttachmentInfo depth_attachment {};
	depth_attachment.imageView               = destination_view;
	depth_attachment.imageLayout             = ColorToMsDepthLayout;
	depth_attachment.loadOp                  = vk::AttachmentLoadOp::eClear;
	depth_attachment.storeOp                 = vk::AttachmentStoreOp::eStore;
	depth_attachment.clearValue.depthStencil = {0.0f, 0};

	vk::RenderingInfo rendering {};
	rendering.renderArea.extent = {destination_info.extent.width, destination_info.extent.height};
	rendering.layerCount        = 1;
	rendering.pDepthAttachment  = &depth_attachment;
	command.beginRendering(&rendering);

	vk::DescriptorImageInfo descriptor_image {};
	descriptor_image.imageView   = source_view;
	descriptor_image.imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
	vk::WriteDescriptorSet descriptor_write {};
	descriptor_write.dstBinding      = 0;
	descriptor_write.descriptorCount = 1;
	descriptor_write.descriptorType  = vk::DescriptorType::eSampledImage;
	descriptor_write.pImageInfo      = &descriptor_image;
	command.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, m_pipeline_layout, 0, 1,
	                             &descriptor_write);
	command.bindPipeline(vk::PipelineBindPoint::eGraphics,
	                     GetPipeline({destination_info.samples, destination_info.pixel_format}));

	const vk::Viewport viewport {0.0f,
	                             0.0f,
	                             static_cast<float>(destination_info.extent.width),
	                             static_cast<float>(destination_info.extent.height),
	                             0.0f,
	                             1.0f};
	const vk::Rect2D   scissor {{0, 0},
	                            {destination_info.extent.width, destination_info.extent.height}};
	command.setViewport(0, 1, &viewport);
	command.setScissor(0, 1, &scissor);
	command.draw(3, 1, 0, 0);
	command.endRendering();
	// The blit's pipeline declares only viewport and scissor dynamic, so binding it replaced the
	// pipeline and the dynamic state the game's draws recorded (KYTY_FIX_DRAW_STATE_FILTER).
	command_buffer.InvalidateGraphicsState();
	// The helper pipeline has static state that invalidates the guest draw's dynamic state.
	m_scheduler.GetDynamicState().Invalidate();
}

void BlitHelper::EnsureDepthToR32Pipeline() {
	if (m_d2r_pipeline != nullptr) {
		return;
	}
	const std::array<vk::DescriptorSetLayoutBinding, 2> bindings {{
	    {0, vk::DescriptorType::eSampledImage, 1, vk::ShaderStageFlagBits::eCompute, nullptr},
	    {1, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute, nullptr},
	}};
	vk::DescriptorSetLayoutCreateInfo descriptor_info {};
	descriptor_info.flags        = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR;
	descriptor_info.bindingCount = static_cast<uint32_t>(bindings.size());
	descriptor_info.pBindings    = bindings.data();
	RequireVulkanSuccess(
	    m_graphics.device.createDescriptorSetLayout(&descriptor_info, nullptr, &m_d2r_descriptor_layout),
	    "create depth-to-r32 descriptor layout");

	const vk::PushConstantRange  push_range {vk::ShaderStageFlagBits::eCompute, 0, sizeof(uint32_t) * 2u};
	vk::PipelineLayoutCreateInfo layout_info {};
	layout_info.setLayoutCount         = 1;
	layout_info.pSetLayouts            = &m_d2r_descriptor_layout;
	layout_info.pushConstantRangeCount = 1;
	layout_info.pPushConstantRanges    = &push_range;
	RequireVulkanSuccess(
	    m_graphics.device.createPipelineLayout(&layout_info, nullptr, &m_d2r_pipeline_layout),
	    "create depth-to-r32 pipeline layout");

	const auto                        compute = CompileSPV(GPU_DEPTH_TO_R32_SPV, m_graphics.device);
	vk::PipelineShaderStageCreateInfo stage {};
	stage.stage  = vk::ShaderStageFlagBits::eCompute;
	stage.module = compute;
	stage.pName  = "main";
	vk::ComputePipelineCreateInfo create {};
	create.stage  = stage;
	create.layout = m_d2r_pipeline_layout;
	const auto result =
	    m_graphics.device.createComputePipelines(nullptr, 1, &create, nullptr, &m_d2r_pipeline);
	m_graphics.device.destroyShaderModule(compute, nullptr);
	RequireVulkanSuccess(result, "create depth-to-r32 compute pipeline");
	SetVulkanObjectNameF(m_graphics.device, m_d2r_pipeline, "Kyty.ZeroStagingDepthToR32");
}

vk::Pipeline BlitHelper::GetR32ToDepthPipeline(vk::Format depth_format) {
	const PipelineKey key {1u, depth_format};
	const auto        cached = std::ranges::find(m_r2d_pipelines, key, &Pipeline::key);
	if (cached != m_r2d_pipelines.end()) {
		return cached->handle;
	}
	if (m_r2d_fragment_shader == nullptr) {
		m_r2d_fragment_shader = CompileSPV(GPU_R32_TO_DEPTH_SPV, m_graphics.device);
	}
	std::array<vk::PipelineShaderStageCreateInfo, 2> stages {};
	stages[0].stage  = vk::ShaderStageFlagBits::eVertex;
	stages[0].module = m_vertex_shader;
	stages[0].pName  = "main";
	stages[1].stage  = vk::ShaderStageFlagBits::eFragment;
	stages[1].module = m_r2d_fragment_shader;
	stages[1].pName  = "main";

	vk::PipelineVertexInputStateCreateInfo   vertex_input {};
	vk::PipelineInputAssemblyStateCreateInfo input_assembly {};
	input_assembly.topology = vk::PrimitiveTopology::eTriangleList;
	vk::PipelineViewportStateCreateInfo viewport {};
	viewport.viewportCount = 1;
	viewport.scissorCount  = 1;
	vk::PipelineRasterizationStateCreateInfo rasterization {};
	rasterization.lineWidth = 1.0f;
	vk::PipelineMultisampleStateCreateInfo multisample {};
	multisample.rasterizationSamples = vk::SampleCountFlagBits::e1;
	vk::PipelineDepthStencilStateCreateInfo depth {};
	depth.depthTestEnable        = VK_TRUE;
	depth.depthWriteEnable       = VK_TRUE;
	depth.depthCompareOp         = vk::CompareOp::eAlways;
	depth.stencilTestEnable      = VK_FALSE;
	depth.front.writeMask        = 0;
	depth.back.writeMask         = 0;
	vk::PipelineColorBlendStateCreateInfo color_blend {};
	const std::array dynamic_states {vk::DynamicState::eViewport, vk::DynamicState::eScissor};
	vk::PipelineDynamicStateCreateInfo dynamic {};
	dynamic.dynamicStateCount = static_cast<uint32_t>(dynamic_states.size());
	dynamic.pDynamicStates    = dynamic_states.data();

	vk::PipelineRenderingCreateInfo rendering {};
	rendering.depthAttachmentFormat   = depth_format;
	rendering.stencilAttachmentFormat = vk::Format::eUndefined;

	vk::GraphicsPipelineCreateInfo create {};
	create.pNext               = &rendering;
	create.stageCount          = static_cast<uint32_t>(stages.size());
	create.pStages             = stages.data();
	create.pVertexInputState   = &vertex_input;
	create.pInputAssemblyState = &input_assembly;
	create.pViewportState      = &viewport;
	create.pRasterizationState = &rasterization;
	create.pMultisampleState   = &multisample;
	create.pDepthStencilState  = &depth;
	create.pColorBlendState    = &color_blend;
	create.pDynamicState       = &dynamic;
	create.layout              = m_pipeline_layout;

	vk::Pipeline pipeline = nullptr;
	RequireVulkanSuccess(
	    m_graphics.device.createGraphicsPipelines(nullptr, 1, &create, nullptr, &pipeline),
	    "create r32-to-depth pipeline");
	SetVulkanObjectNameF(m_graphics.device, pipeline, "Kyty.ZeroStagingR32ToDepth");
	m_r2d_pipelines.push_back({key, pipeline});
	return pipeline;
}

bool BlitHelper::CopyDepthToR32(Image& source, Image& destination) {
	if (source.backing.image == nullptr || destination.backing.image == nullptr ||
	    source.backing.samples != 1 || destination.backing.samples != 1 ||
	    source.backing.image_type != vk::ImageType::e2D ||
	    destination.backing.image_type != vk::ImageType::e2D ||
	    source.backing.extent != destination.backing.extent ||
	    source.info.GetColorTransform() != ColorTransform::None ||
	    destination.info.GetColorTransform() != ColorTransform::None ||
	    (source.backing.format != vk::Format::eD32Sfloat &&
	     source.backing.format != vk::Format::eD32SfloatS8Uint) ||
	    destination.backing.format != vk::Format::eR32Sfloat ||
	    !(source.backing.usage & vk::ImageUsageFlagBits::eSampled) ||
	    !(destination.backing.usage & vk::ImageUsageFlagBits::eStorage) ||
	    !(destination.backing.flags & vk::ImageCreateFlagBits::eMutableFormat)) {
		return false;
	}
	const uint32_t levels = std::min(source.backing.mip_levels, destination.backing.mip_levels);
	const uint32_t layers = std::min(source.backing.layers, destination.backing.layers);
	if (levels == 0 || layers == 0) {
		return false;
	}
	m_scheduler.EndRendering();
	EnsureDepthToR32Pipeline();

	auto& command_buffer = m_scheduler.Current();
	auto  command        = command_buffer.Handle();
	source.Transit(vk::ImageLayout::eShaderReadOnlyOptimal, vk::AccessFlagBits2::eShaderRead, {}, command);
	destination.Transit(vk::ImageLayout::eGeneral, vk::AccessFlagBits2::eShaderStorageWrite, {}, command);
	GpuCheckpoints::Mark(command, 0xFEED000000000000ull | (8ull << 16u) | 0x25d1u);
	command.bindPipeline(vk::PipelineBindPoint::eCompute, m_d2r_pipeline);

	for (uint32_t level = 0; level < levels; ++level) {
		const uint32_t width  = std::max(source.backing.extent.width >> level, 1u);
		const uint32_t height = std::max(source.backing.extent.height >> level, 1u);
		for (uint32_t layer = 0; layer < layers; ++layer) {
			ImageViewInfo src_view_info {};
			src_view_info.format     = source.backing.format;
			src_view_info.type       = vk::ImageViewType::e2D;
			src_view_info.aspect     = vk::ImageAspectFlagBits::eDepth;
			src_view_info.base_level = level;
			src_view_info.base_layer = layer;
			src_view_info.usage      = vk::ImageUsageFlagBits::eSampled;
			const auto src_view      = source.FindView(src_view_info);

			ImageViewInfo dst_view_info {};
			dst_view_info.format     = vk::Format::eR32Uint;
			dst_view_info.type       = vk::ImageViewType::e2D;
			dst_view_info.aspect     = vk::ImageAspectFlagBits::eColor;
			dst_view_info.base_level = level;
			dst_view_info.base_layer = layer;
			dst_view_info.usage      = vk::ImageUsageFlagBits::eStorage;
			const auto dst_view      = destination.FindView(dst_view_info);

			const vk::DescriptorImageInfo src_desc {nullptr, src_view, vk::ImageLayout::eShaderReadOnlyOptimal};
			const vk::DescriptorImageInfo dst_desc {nullptr, dst_view, vk::ImageLayout::eGeneral};
			std::array<vk::WriteDescriptorSet, 2> writes {};
			writes[0].dstBinding      = 0;
			writes[0].descriptorCount = 1;
			writes[0].descriptorType  = vk::DescriptorType::eSampledImage;
			writes[0].pImageInfo      = &src_desc;
			writes[1].dstBinding      = 1;
			writes[1].descriptorCount = 1;
			writes[1].descriptorType  = vk::DescriptorType::eStorageImage;
			writes[1].pImageInfo      = &dst_desc;
			command.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, m_d2r_pipeline_layout, 0,
			                             static_cast<uint32_t>(writes.size()), writes.data());
			const std::array<uint32_t, 2> params {width, height};
			command.pushConstants(m_d2r_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
			                      sizeof(params), params.data());
			command.dispatch((width + 15u) / 16u, (height + 15u) / 16u, 1u);
		}
	}
	destination.Transit(vk::ImageLayout::eGeneral,
	                    vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eTransferRead, {}, command);
	return true;
}

bool BlitHelper::CopyR32ToDepth(Image& source, Image& destination) {
	if (source.backing.image == nullptr || destination.backing.image == nullptr ||
	    source.backing.samples != 1 || destination.backing.samples != 1 ||
	    source.backing.image_type != vk::ImageType::e2D ||
	    destination.backing.image_type != vk::ImageType::e2D ||
	    source.backing.extent != destination.backing.extent ||
	    source.info.GetColorTransform() != ColorTransform::None ||
	    destination.info.GetColorTransform() != ColorTransform::None ||
	    source.backing.format != vk::Format::eR32Sfloat ||
	    (destination.backing.format != vk::Format::eD32Sfloat &&
	     destination.backing.format != vk::Format::eD32SfloatS8Uint) ||
	    !(source.backing.usage & vk::ImageUsageFlagBits::eSampled) ||
	    !(destination.backing.usage & vk::ImageUsageFlagBits::eDepthStencilAttachment)) {
		return false;
	}
	const uint32_t levels = std::min(source.backing.mip_levels, destination.backing.mip_levels);
	const uint32_t layers = std::min(source.backing.layers, destination.backing.layers);
	if (levels == 0 || layers == 0) {
		return false;
	}
	m_scheduler.EndRendering();

	auto& command_buffer = m_scheduler.Current();
	auto  command        = command_buffer.Handle();
	source.Transit(vk::ImageLayout::eShaderReadOnlyOptimal, vk::AccessFlagBits2::eShaderRead, {}, command);
	destination.Transit(vk::ImageLayout::eDepthStencilAttachmentOptimal,
	                    vk::AccessFlagBits2::eDepthStencilAttachmentRead |
	                        vk::AccessFlagBits2::eDepthStencilAttachmentWrite,
	                    {}, command);
	GpuCheckpoints::Mark(command, 0xFEED000000000000ull | (8ull << 16u) | 0x25d2u);
	const auto pipeline = GetR32ToDepthPipeline(destination.backing.format);

	for (uint32_t level = 0; level < levels; ++level) {
		const uint32_t width  = std::max(destination.backing.extent.width >> level, 1u);
		const uint32_t height = std::max(destination.backing.extent.height >> level, 1u);
		for (uint32_t layer = 0; layer < layers; ++layer) {
			ImageViewInfo src_view_info {};
			src_view_info.format     = source.backing.format;
			src_view_info.type       = vk::ImageViewType::e2D;
			src_view_info.aspect     = vk::ImageAspectFlagBits::eColor;
			src_view_info.base_level = level;
			src_view_info.base_layer = layer;
			src_view_info.usage      = vk::ImageUsageFlagBits::eSampled;
			const auto src_view      = source.FindView(src_view_info);

			ImageViewInfo dst_view_info {};
			dst_view_info.format     = destination.backing.format;
			dst_view_info.type       = vk::ImageViewType::e2D;
			dst_view_info.aspect     = vk::ImageAspectFlagBits::eDepth;
			dst_view_info.base_level = level;
			dst_view_info.base_layer = layer;
			dst_view_info.usage      = vk::ImageUsageFlagBits::eDepthStencilAttachment;
			const auto dst_view      = destination.FindView(dst_view_info);

			vk::RenderingAttachmentInfo depth_attachment {};
			depth_attachment.imageView   = dst_view;
			depth_attachment.imageLayout = vk::ImageLayout::eDepthStencilAttachmentOptimal;
			depth_attachment.loadOp      = vk::AttachmentLoadOp::eDontCare;
			depth_attachment.storeOp     = vk::AttachmentStoreOp::eStore;

			vk::RenderingInfo rendering {};
			rendering.renderArea.extent = {width, height};
			rendering.layerCount        = 1;
			rendering.pDepthAttachment  = &depth_attachment;
			command.beginRendering(&rendering);

			const vk::DescriptorImageInfo descriptor_image {nullptr, src_view,
			                                                vk::ImageLayout::eShaderReadOnlyOptimal};
			vk::WriteDescriptorSet        descriptor_write {};
			descriptor_write.dstBinding      = 0;
			descriptor_write.descriptorCount = 1;
			descriptor_write.descriptorType  = vk::DescriptorType::eSampledImage;
			descriptor_write.pImageInfo      = &descriptor_image;
			command.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, m_pipeline_layout, 0, 1,
			                             &descriptor_write);
			command.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline);

			const vk::Viewport viewport {0.0f, 0.0f, static_cast<float>(width),
			                             static_cast<float>(height), 0.0f, 1.0f};
			const vk::Rect2D   scissor {{0, 0}, {width, height}};
			command.setViewport(0, 1, &viewport);
			command.setScissor(0, 1, &scissor);
			command.draw(3, 1, 0, 0);
			command.endRendering();
		}
	}
	destination.Transit(vk::ImageLayout::eGeneral,
	                    vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eTransferRead, {}, command);
	command_buffer.InvalidateGraphicsState();
	m_scheduler.GetDynamicState().Invalidate();
	return true;
}

} // namespace Libs::Graphics
