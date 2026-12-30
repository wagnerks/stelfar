#ifdef _WIN32
#include "rhi/D3DRecording.h"

#include <algorithm>
#include <cstring>
#include <utility>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "rhi/D3DCommon.h"
#include "rhi/RhiLog.h"

namespace SFE::Render::D3DCommon {
	namespace {
		std::wstring widen(const char* text) {
			if (!text) {
				return {};
			}
			const int chars = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
			if (chars <= 1) {
				return {};
			}
			std::wstring out(static_cast<size_t>(chars - 1), L'\0');
			MultiByteToWideChar(CP_UTF8, 0, text, -1, out.data(), chars);
			return out;
		}
	}

	// ---- Passes, layouts, sets ----

	RenderPassHandle Recorder::createRenderPass(const RenderPassDesc& desc) {
		RenderPass pass;
		pass.desc = desc;
		RenderPassHandle handle;
		handle.id = m_passes.store(std::move(pass));
		return handle;
	}

	void Recorder::destroyRenderPass(const RenderPassHandle pass) {
		m_passes.recycle(pass.id);
	}

	const RenderPass* Recorder::pass(const RenderPassHandle pass) const {
		return live(m_passes, pass.id);
	}

	DescriptorSetLayoutHandle Recorder::createLayout(const DescriptorSetLayoutDesc& desc) {
		if (descriptorLayoutHasDuplicateBinding(desc)) {
			RhiLog::error("createDescriptorSetLayout: a binding number is declared twice; one binding, one descriptor");
			return {};
		}
		SetLayout layout;
		layout.desc = desc;
		DescriptorSetLayoutHandle handle;
		handle.id = m_layouts.store(std::move(layout));
		return handle;
	}

	void Recorder::destroyLayout(const DescriptorSetLayoutHandle layout) {
		m_layouts.recycle(layout.id);
	}

	DescriptorSetHandle Recorder::allocateSet(const DescriptorSetLayoutHandle layout) {
		const auto* layoutObj = live(m_layouts, layout.id);
		if (!layoutObj) {
			return {};
		}
		DescriptorSet set;
		set.layout = layoutObj->desc;
		set.bindings->reserve(set.layout.bindings.size());
		for (const auto& binding : set.layout.bindings) {
			BindingData data;
			data.binding = binding.binding;
			data.type = binding.type;
			set.bindings->push_back(std::move(data));
		}
		DescriptorSetHandle handle;
		handle.id = m_sets.store(std::move(set));
		return handle;
	}

	void Recorder::freeSet(const DescriptorSetHandle set) {
		m_sets.recycle(set.id);
	}

	void Recorder::updateSets(const std::vector<WriteDescriptor>& writes) {
		for (const auto& write : writes) {
			auto* set = live(m_sets, write.set.id);
			if (!set) {
				continue;
			}
			// The layout fixes the descriptor's type at every binding, and its number alone names it.
			const DescriptorSetLayoutBinding* declared = nullptr;
			for (const auto& binding : set->layout.bindings) {
				if (binding.binding == write.binding) {
					declared = &binding;
					break;
				}
			}
			if (!declared) {
				RhiLog::error("updateDescriptorSets: set has no binding %u", write.binding);
				continue;
			}
			if (!writeFits(write, *declared)) {
				continue;
			}
			if (set->bindings.use_count() > 1) {
				set->bindings = std::make_shared<Bindings>(*set->bindings);
			}
			BindingData* slot = nullptr;
			for (auto& binding : *set->bindings) {
				if (binding.binding == write.binding) {
					slot = &binding;
					break;
				}
			}
			if (!slot) {
				set->bindings->push_back({ write.binding, declared->type, {}, {} });
				slot = &set->bindings->back();
			}
			switch (declared->type) {
			case DescriptorType::UniformBufferDynamic:
			case DescriptorType::StorageBufferDynamic:
				if (std::any_of(write.buffers.begin(), write.buffers.end(), [](const DescriptorBufferInfo& b) { return b.range == 0; })) {
					RhiLog::error("updateDescriptorSets: dynamic binding %u needs a range", write.binding);
					break;
				}
				placeElements(slot->buffers, write.arrayElement, write.buffers);
				break;
			case DescriptorType::UniformBuffer:
			case DescriptorType::StorageBuffer:
				placeElements(slot->buffers, write.arrayElement, write.buffers);
				break;
			case DescriptorType::CombinedImageSampler:
			case DescriptorType::StorageImage:
				placeElements(slot->images, write.arrayElement, write.images);
				break;
			}
		}
	}

	// ---- Lists ----

	CommandListHandle Recorder::begin(const CommandListType type) {
		CommandList list;
		list.type = type;
		list.recording = true;
		list.commands.swap(m_spareCommands);
		list.commands.clear();
		CommandListHandle handle;
		handle.id = m_lists.store(std::move(list));
		if (handle) {
			++m_openLists;
		}
		return handle;
	}

	void Recorder::end(const CommandListHandle cmd) {
		if (auto* list = live(m_lists, cmd.id)) {
			join(cmd, list->forked);
			list->recording = false;
		}
	}

	CommandListHandle Recorder::fork(const CommandListHandle cmd) {
		auto* list = recording(cmd);
		if (!list || list->beside) {
			return cmd;
		}
		if (list->inPass || list->forked) {
			RhiLog::error("cmdFork %s: recorded in its place", list->forked ? "with work beside the list already" : "inside a render pass");
			return cmd;
		}
		const CommandListHandle forked = begin(CommandListType::Compute);
		auto* beside = recording(forked);
		if (!beside) {
			return cmd;
		}
		beside->beside = true;
		list->forked = forked;
		list->besides.push_back(forked);
		list->lastPipeline = {};
		list->commands.emplace_back(CmdFork{ forked });
		return forked;
	}

	void Recorder::join(const CommandListHandle cmd, const CommandListHandle forked) {
		auto* list = recording(cmd);
		auto* beside = live(m_lists, forked.id);
		if (cmd.id == forked.id || !list || !beside || list->forked.id != forked.id) {
			return;
		}
		if (list->inPass) {
			RhiLog::error("cmdJoin inside a render pass: joined as the list ends");
			return;
		}
		beside->recording = false;
		list->forked = {};
		list->lastPipeline = {};
		list->commands.emplace_back(CmdJoin{});
	}

	CommandList* Recorder::recordingDrawing(const CommandListHandle cmd, const char* command) {
		auto* list = recording(cmd);
		if (list && list->beside) {
			RhiLog::error("%s on a list beside the drawing (cmdFork), dropped", command);
			return nullptr;
		}
		return list;
	}

	CommandList* Recorder::recording(const CommandListHandle cmd) {
		auto* list = live(m_lists, cmd.id);
		return list && list->recording ? list : nullptr;
	}

	CommandList* Recorder::list(const CommandListHandle cmd) {
		return live(m_lists, cmd.id);
	}

	bool Recorder::finish(const CommandListHandle cmd) {
		auto* list = live(m_lists, cmd.id);
		if (!list) {
			return m_openLists == 0;
		}
		for (const auto beside : std::exchange(list->besides, {})) {
			finish(beside);
		}
		list->commands.clear();
		list->pushData.clear();
		m_spareCommands.swap(list->commands);
		m_lists.recycle(cmd.id);
		if (m_openLists > 0) {
			--m_openLists;
		}
		return m_openLists == 0;
	}

	void Recorder::beginPass(const CommandListHandle cmd, const RenderPassBeginInfo& info) {
		auto* list = recordingDrawing(cmd, "cmdBeginRenderPass");
		if (!list) {
			return;
		}
		list->inPass = true;
		CmdBeginPass rec;
		rec.info = info;
		rec.info.overrideClearColors = {};
		rec.info.overrideClearDepth = nullptr;
		rec.info.overrideClearStencil = nullptr;
		// As many as it gives, up to the attachments there can be; the rest take the pass's own.
		rec.overrideColorCount = static_cast<uint32_t>((std::min)(info.overrideClearColors.size(), rec.clearColors.size()));
		for (uint32_t i = 0; i < rec.overrideColorCount; ++i) {
			rec.clearColors[i] = info.overrideClearColors[i];
		}
		if (info.overrideClearDepth) {
			rec.clearDepth = *info.overrideClearDepth;
			rec.overrideDepth = true;
		}
		if (info.overrideClearStencil) {
			rec.clearStencil = *info.overrideClearStencil;
			rec.overrideStencil = true;
		}
		list->commands.emplace_back(rec);
	}

	void Recorder::endPass(const CommandListHandle cmd) {
		if (auto* list = recording(cmd)) {
			list->inPass = false;
			list->commands.emplace_back(CmdEndPass{});
		}
	}

	void Recorder::bindPipeline(const CommandListHandle cmd, const PipelineHandle pipeline) {
		if (auto* list = recording(cmd)) {
			list->commands.emplace_back(CmdBindPipeline{ pipeline });
			list->lastPipeline = pipeline;
		}
	}

	PipelineHandle Recorder::lastPipeline(const CommandListHandle cmd) {
		const auto* list = recording(cmd);
		return list ? list->lastPipeline : PipelineHandle{};
	}

	void Recorder::bindVertexBuffer(const CommandListHandle cmd, const uint32_t slot, const BufferHandle buffer, const uint32_t offset) {
		auto* list = recording(cmd);
		if (!list || slot >= kMaxVertexBuffers) {
			return;
		}
		list->commands.emplace_back(CmdBindVertex{ slot, buffer, offset });
	}

	void Recorder::bindIndexBuffer(const CommandListHandle cmd, const BufferHandle buffer, const IndexType type, const uint32_t offset) {
		if (auto* list = recording(cmd)) {
			list->commands.emplace_back(CmdBindIndex{ buffer, type, offset });
		}
	}

	void Recorder::bindSets(const CommandListHandle cmd, const bool compute, const uint32_t firstSet, const DescriptorSetHandle* sets,
		const uint32_t setCount, const uint32_t* dynamicOffsets, const uint32_t dynamicOffsetCount)
	{
		auto* list = recording(cmd);
		if (!list || !sets || setCount == 0) {
			return;
		}
		if (firstSet + setCount > kMaxSets) {
			RhiLog::error("cmdBindDescriptorSets: sets %u..%u, at most %u", firstSet, firstSet + setCount - 1, kMaxSets);
			return;
		}
		CmdBindSets rec;
		rec.compute = compute;
		rec.firstSet = firstSet;
		rec.count = setCount;
		uint32_t nextOffset = 0;
		for (uint32_t i = 0; i < setCount; ++i) {
			const auto* set = live(m_sets, sets[i].id);
			if (!set) {
				// The whole bind, as every backend: none of its sets bound, what was bound before kept.
				RhiLog::error("cmdBindDescriptorSets: set %u is not live; nothing bound", firstSet + i);
				return;
			}
			rec.sets[i] = set->bindings;
			// As Vulkan takes them: the set's dynamic descriptors in ascending binding number, one offset an element.
			std::vector<const BindingData*> dynamic;
			for (const auto& binding : *set->bindings) {
				if (isDynamicDescriptor(binding.type)) {
					dynamic.push_back(&binding);
				}
			}
			std::sort(dynamic.begin(), dynamic.end(), [](const auto* a, const auto* b) { return a->binding < b->binding; });
			for (const auto* binding : dynamic) {
				for (uint32_t element = 0; element < binding->buffers.size(); ++element) {
					if (dynamicOffsets && nextOffset < dynamicOffsetCount) {
						rec.dynamic[i].push_back({ binding->binding, element, dynamicOffsets[nextOffset] });
					}
					++nextOffset;
				}
			}
		}
		if (nextOffset != (dynamicOffsets ? dynamicOffsetCount : 0)) {
			RhiLog::error("cmdBindDescriptorSets: %u dynamic offsets for %u dynamic descriptors", dynamicOffsets ? dynamicOffsetCount : 0, nextOffset);
		}
		list->commands.emplace_back(std::move(rec));
	}

	void Recorder::push(const CommandListHandle cmd, const void* data, const uint32_t size) {
		auto* list = recording(cmd);
		if (!list || !data || size == 0) {
			return;
		}
		if (size > kPushBytes) {
			RhiLog::error("cmdPushConstants: %u bytes; at most %u", size, kPushBytes);
			return;
		}
		const auto offset = static_cast<uint32_t>(list->pushData.size());
		list->pushData.insert(list->pushData.end(), static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
		list->commands.emplace_back(CmdPush{ offset, size });
	}

	void Recorder::draw(const CommandListHandle cmd, const uint32_t vertexCount, const uint32_t instanceCount, const uint32_t firstVertex,
		const uint32_t firstInstance)
	{
		if (auto* list = recording(cmd); list && vertexCount > 0 && instanceCount > 0) {
			list->commands.emplace_back(CmdDraw{ vertexCount, instanceCount, firstVertex, firstInstance });
		}
	}

	void Recorder::drawIndexed(const CommandListHandle cmd, const uint32_t indexCount, const uint32_t instanceCount, const uint32_t firstIndex,
		const int32_t vertexOffset, const uint32_t firstInstance)
	{
		if (auto* list = recording(cmd); list && indexCount > 0 && instanceCount > 0) {
			list->commands.emplace_back(CmdDrawIndexed{ indexCount, instanceCount, firstIndex, vertexOffset, firstInstance });
		}
	}

	void Recorder::drawIndirect(const CommandListHandle cmd, const CmdDrawIndirect& draw) {
		if (auto* list = recording(cmd); list && draw.drawCount > 0) {
			list->commands.emplace_back(draw);
		}
	}

	void Recorder::dispatch(const CommandListHandle cmd, const uint32_t x, const uint32_t y, const uint32_t z) {
		if (auto* list = recording(cmd); list && x > 0 && y > 0 && z > 0) {
			list->commands.emplace_back(CmdDispatch{ x, y, z });
		}
	}

	void Recorder::dispatchIndirect(const CommandListHandle cmd, const BufferHandle buffer, const size_t offset) {
		if (auto* list = recording(cmd); list && buffer) {
			list->commands.emplace_back(CmdDispatch{ 0, 0, 0, buffer, offset });
		}
	}

	void Recorder::blit(const CommandListHandle cmd, const FramebufferHandle src, const FramebufferHandle dst, const BlitMask mask,
		const BlitFilter filter)
	{
		if (auto* list = recordingDrawing(cmd, "cmdBlit")) {
			list->commands.emplace_back(CmdBlit{ src, dst, mask, filter });
		}
	}

	void Recorder::scissor(const CommandListHandle cmd, const int32_t x, const int32_t y, const uint32_t width, const uint32_t height) {
		if (auto* list = recording(cmd)) {
			list->commands.emplace_back(CmdScissor{ x, y, width, height });
		}
	}

	void Recorder::depthBias(const CommandListHandle cmd, const float constant, const float slope, const float clamp) {
		if (auto* list = recording(cmd)) {
			list->commands.emplace_back(CmdDepthBias{ constant, slope, clamp });
		}
	}

	void Recorder::copyBuffer(const CommandListHandle cmd, const CmdCopyBuffer& copy) {
		if (auto* list = recording(cmd); list && copy.size > 0) {
			list->commands.emplace_back(copy);
		}
	}

	void Recorder::copyTexture(const CommandListHandle cmd, const TextureHandle src, const TextureDesc& srcDesc, const TextureHandle dst,
		const TextureDesc& dstDesc, const TextureCopy* copies, const size_t count)
	{
		auto* list = recordingDrawing(cmd, "cmdCopyTexture");
		if (!list) {
			return;
		}
		CmdCopyTexture command{ src, dst, {} };
		for (size_t i = 0; i < count; ++i) {
			if (textureCopyFits(srcDesc, dstDesc, copies[i])) {
				command.copies.push_back(copies[i]);
			}
		}
		if (!command.copies.empty()) {
			list->commands.emplace_back(std::move(command));
		}
	}

	void Recorder::region(const CommandListHandle cmd, const char* name) {
		if (auto* list = recording(cmd)) {
			list->commands.emplace_back(CmdRegion{ widen(name), true });
		}
	}

	void Recorder::endRegion(const CommandListHandle cmd) {
		if (auto* list = recording(cmd)) {
			list->commands.emplace_back(CmdRegion{ {}, false });
		}
	}

	void Recorder::mark(const CommandListHandle cmd, const char* label, const bool endsPass) {
		if (auto* list = recording(cmd)) {
			list->commands.emplace_back(CmdMark{ label, endsPass });
		}
	}

	ScissorRect scissorRect(const CmdScissor& scissor, const int passWidth, const int passHeight) {
		// The caller's rows from the bottom, as OpenGL counts them, turned over as the other backends do.
		const int fbW = passWidth > 0 ? passWidth : 1;
		const int fbH = passHeight > 0 ? passHeight : 1;
		int x0 = scissor.x;
		int y0 = fbH - scissor.y - static_cast<int>(scissor.height);
		int x1 = x0 + static_cast<int>(scissor.width);
		int y1 = y0 + static_cast<int>(scissor.height);
		x0 = (std::max)(0, x0);
		y0 = (std::max)(0, y0);
		x1 = (std::min)(fbW, x1);
		y1 = (std::min)(fbH, y1);
		if (x1 <= x0 || y1 <= y0) {
			return {};
		}
		return { x0, y0, x1, y1 };
	}
}
#endif
