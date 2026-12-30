#pragma once
#ifdef _WIN32

#include <array>
#include <memory>
#include <string>
#include <variant>
#include <vector>

#include "rhi/HandlePool.h"
#include "rhi/RenderHardwareInterface.h"

// What the Direct3D 11 and 12 backends keep alike: the render passes, set layouts and descriptor sets as the RHI
// describes them, and command lists recorded as data and replayed at submit -- so a list's transient memory and its
// cmdUpdateBuffer writes are in place before any of its commands run, as on OpenGL, and each backend turns the list
// into its own calls knowing everything it holds.
namespace SFE::Render::D3DCommon {
	struct RenderPass {
		RenderPassDesc desc{};
		uint32_t generation = 0;
		bool live = false;
	};

	struct SetLayout {
		DescriptorSetLayoutDesc desc{};
		uint32_t generation = 0;
		bool live = false;
	};

	struct BindingData {
		uint32_t binding = 0;
		DescriptorType type = DescriptorType::UniformBuffer;
		std::vector<DescriptorBufferInfo> buffers;
		std::vector<DescriptorImageInfo> images;
	};
	using Bindings = std::vector<BindingData>;

	struct DescriptorSet {
		DescriptorSetLayoutDesc layout{};
		// Shared with the binds recorded from it: a bind keeps what it saw, and a later write copies first.
		std::shared_ptr<Bindings> bindings = std::make_shared<Bindings>();
		uint32_t generation = 0;
		bool live = false;
	};

	inline constexpr uint32_t kMaxSets = 8;
	inline constexpr uint32_t kMaxVertexBuffers = 16;
	inline constexpr uint32_t kPushBytes = 256;

	struct CmdBeginPass {
		RenderPassBeginInfo info{};
		std::array<RhiVec4, 8> clearColors{};
		float clearDepth = 1.f;
		uint8_t clearStencil = 0;
		uint32_t overrideColorCount = 0; // the attachments clearColors names; those past it take the pass's own
		bool overrideDepth = false;
		bool overrideStencil = false;
	};
	struct CmdEndPass {};
	struct CmdBindPipeline { PipelineHandle pipeline; };
	struct CmdBindVertex { uint32_t slot = 0; BufferHandle buffer; uint32_t offset = 0; };
	struct CmdBindIndex { BufferHandle buffer; IndexType type = IndexType::Uint16; uint32_t offset = 0; };
	struct DynamicOffset { uint32_t binding = 0; uint32_t element = 0; uint32_t offset = 0; };
	struct CmdBindSets {
		bool compute = false; // the point: as the pipeline it was given for the layout
		uint32_t firstSet = 0;
		uint32_t count = 0;
		std::array<std::shared_ptr<const Bindings>, kMaxSets> sets{};
		std::array<std::vector<DynamicOffset>, kMaxSets> dynamic{};
	};
	struct CmdPush { uint32_t offset = 0; uint32_t size = 0; }; // into the list's pushData
	struct CmdDraw { uint32_t vertexCount = 0, instanceCount = 1, firstVertex = 0, firstInstance = 0; };
	struct CmdDrawIndexed { uint32_t indexCount = 0, instanceCount = 1, firstIndex = 0; int32_t vertexOffset = 0; uint32_t firstInstance = 0; };
	struct CmdDrawIndirect {
		BufferHandle buffer;
		size_t offset = 0;
		uint32_t drawCount = 1;
		uint32_t stride = 16;
		bool indexed = false;
		BufferHandle countBuffer; // the count's, for cmdDrawIndexedIndirectCount
		size_t countOffset = 0;
	};
	// With `indirect` the counts are read on the GPU from it at `offset` (cmdDispatchIndirect), x, y and z unused.
	struct CmdDispatch { uint32_t x = 1, y = 1, z = 1; BufferHandle indirect; size_t offset = 0; };
	struct CmdBlit { FramebufferHandle src; FramebufferHandle dst; BlitMask mask = BlitMask::Color; BlitFilter filter = BlitFilter::Nearest; };
	struct CmdScissor { int32_t x = 0, y = 0; uint32_t width = 0, height = 0; };
	struct CmdDepthBias { float constant = 0.f, slope = 0.f, clamp = 0.f; };
	struct CmdCopyBuffer { BufferHandle src; BufferHandle dst; size_t srcOffset = 0, dstOffset = 0, size = 0; };
	struct CmdCopyTexture { TextureHandle src; TextureHandle dst; std::vector<TextureCopy> copies; };
	struct CmdRegion { std::wstring name; bool begin = true; };
	struct CmdMark { const char* label = nullptr; bool endsPass = false; };
	struct CmdFork { CommandListHandle list; }; // `list` runs beside what follows it (cmdFork), up to the CmdJoin
	struct CmdJoin {};

	using Command = std::variant<CmdBeginPass, CmdEndPass, CmdBindPipeline, CmdBindVertex, CmdBindIndex, CmdBindSets, CmdPush, CmdDraw,
		CmdDrawIndexed, CmdDrawIndirect, CmdDispatch, CmdBlit, CmdScissor, CmdDepthBias, CmdCopyBuffer, CmdCopyTexture, CmdRegion, CmdMark, CmdFork,
		CmdJoin>;

	struct CommandList {
		CommandListType type = CommandListType::Graphics;
		bool recording = false;
		PipelineHandle lastPipeline{}; // bound last, at either point: whose layout a bind of sets with none takes
		std::vector<Command> commands;
		std::vector<uint8_t> pushData;
		bool inPass = false;
		bool beside = false;                    // forked off another
		CommandListHandle forked{};             // the one open beside it
		std::vector<CommandListHandle> besides; // every one forked off it, let go of with it
		uint32_t generation = 0;
		bool live = false;
	};

	// The passes, layouts, sets and lists, and every recording call that needs nothing of a backend's own. Passes,
	// layouts and sets are made and looked up from any thread (HandlePool); they are let go of, and sets written, only on
	// the device's thread, where the backend sends those asked for on others (DeviceMailbox): a bind reads a set's
	// bindings as the device's thread records. Lists are the device's thread's alone.
	class Recorder {
	public:
		RenderPassHandle createRenderPass(const RenderPassDesc& desc);
		void destroyRenderPass(RenderPassHandle pass);
		const RenderPass* pass(RenderPassHandle pass) const;

		DescriptorSetLayoutHandle createLayout(const DescriptorSetLayoutDesc& desc);
		void destroyLayout(DescriptorSetLayoutHandle layout);
		DescriptorSetHandle allocateSet(DescriptorSetLayoutHandle layout);
		void freeSet(DescriptorSetHandle set);
		void updateSets(const std::vector<WriteDescriptor>& writes);

		CommandListHandle begin(CommandListType type);
		void end(CommandListHandle cmd);
		// The list `cmd` names while it is being recorded; null once it is ended or submitted.
		CommandList* recording(CommandListHandle cmd);
		// Any list, recorded or not: what submit replays.
		CommandList* list(CommandListHandle cmd);
		// After its replay: the list back to the pool. True when no list is open any more, so what was destroyed while
		// lists were open can go now.
		bool finish(CommandListHandle cmd);
		bool listsOpen() const { return m_openLists > 0; }
		// A list whose commands run beside those recorded into `cmd` until the join; `cmd` where it cannot be. One left
		// open is joined by end().
		CommandListHandle fork(CommandListHandle cmd);
		void join(CommandListHandle cmd, CommandListHandle forked);

		void beginPass(CommandListHandle cmd, const RenderPassBeginInfo& info);
		void endPass(CommandListHandle cmd);
		void bindVertexBuffer(CommandListHandle cmd, uint32_t slot, BufferHandle buffer, uint32_t offset);
		void bindIndexBuffer(CommandListHandle cmd, BufferHandle buffer, IndexType type, uint32_t offset);
		// `compute`: the point the sets are bound for, as the pipeline given for the layout is.
		void bindSets(CommandListHandle cmd, bool compute, uint32_t firstSet, const DescriptorSetHandle* sets, uint32_t setCount,
			const uint32_t* dynamicOffsets, uint32_t dynamicOffsetCount);
		void push(CommandListHandle cmd, const void* data, uint32_t size);
		void draw(CommandListHandle cmd, uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance);
		void drawIndexed(CommandListHandle cmd, uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t vertexOffset,
			uint32_t firstInstance);
		void drawIndirect(CommandListHandle cmd, const CmdDrawIndirect& draw);
		void dispatch(CommandListHandle cmd, uint32_t x, uint32_t y, uint32_t z);
		void dispatchIndirect(CommandListHandle cmd, BufferHandle buffer, size_t offset);
		void blit(CommandListHandle cmd, FramebufferHandle src, FramebufferHandle dst, BlitMask mask, BlitFilter filter);
		void scissor(CommandListHandle cmd, int32_t x, int32_t y, uint32_t width, uint32_t height);
		void depthBias(CommandListHandle cmd, float constant, float slope, float clamp);
		void copyBuffer(CommandListHandle cmd, const CmdCopyBuffer& copy);
		// The parts of `src` into `dst` that can be copied (textureCopyFits), the two as they are described.
		void copyTexture(CommandListHandle cmd, TextureHandle src, const TextureDesc& srcDesc, TextureHandle dst, const TextureDesc& dstDesc,
			const TextureCopy* copies, size_t count);
		void region(CommandListHandle cmd, const char* name);
		void endRegion(CommandListHandle cmd);
		void mark(CommandListHandle cmd, const char* label, bool endsPass);
		void bindPipeline(CommandListHandle cmd, PipelineHandle pipeline);
		// The pipeline `cmd` bound last, at either point; none once it is no longer recorded.
		PipelineHandle lastPipeline(CommandListHandle cmd);

	private:
		// The list recorded, for a command one beside the drawing does not take: said there, and none.
		CommandList* recordingDrawing(CommandListHandle cmd, const char* command);

		HandlePool<RenderPass> m_passes;
		HandlePool<SetLayout> m_layouts;
		HandlePool<DescriptorSet> m_sets;
		HandlePool<CommandList> m_lists;
		std::vector<Command> m_spareCommands;
		uint32_t m_openLists = 0;
	};

	// The scissor a list sets, as the caller gives it (rows counted from the bottom, as OpenGL counts them), as Direct3D
	// takes it in a pass `passWidth` x `passHeight`: memory rows, clipped. Empty when nothing is left.
	struct ScissorRect {
		int left = 0, top = 0, right = 0, bottom = 0;
	};
	ScissorRect scissorRect(const CmdScissor& scissor, int passWidth, int passHeight);
}
#endif
