#pragma once
#ifdef _WIN32

#include <array>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

#include "rhi/D3DCommon.h"
#include "rhi/D3DShaderCompiler.h"
#include "rhi/RenderHardwareInterface.h"

struct ID3D11Device1;
struct ID3D11DeviceContext1;
struct ID3D11Resource;
struct ID3D11Buffer;
struct ID3D11ShaderResourceView;
struct ID3D11UnorderedAccessView;
struct ID3D11RenderTargetView;
struct ID3D11DepthStencilView;
struct ID3D11SamplerState;
struct ID3D11VertexShader;
struct ID3D11PixelShader;
struct ID3D11ComputeShader;
struct ID3D11InputLayout;
struct ID3D11RasterizerState;
struct ID3D11DepthStencilState;
struct ID3D11BlendState;
struct ID3D11Query;
struct ID3DUserDefinedAnnotation;
struct ID3D11InfoQueue;
struct IDXGISwapChain1;
struct IDXGIFactory2;

namespace SFE::Render {
	// Direct3D 11. Lists are recorded and replayed on the immediate context at submit, as OpenGL's are, so a list's
	// transient memory and its cmdUpdateBuffer writes are in place before any of its draws run, and Direct3D 11 itself
	// orders everything after. Shaders: SPIR-V made HLSL by SPIRV-Cross and compiled by FXC (shader model 5.0), each
	// pipeline giving its stages' descriptors registers of their own (Direct3D 11 has 14 constant buffers and 16
	// samplers a stage, the engine's bindings go past 60). No tessellation: its shaders are refused, and the engine
	// draws without.
	class D3D11RHI final : public RenderHardwareInterface {
	public:
		D3D11RHI();
		~D3D11RHI() override;

		[[nodiscard]] bool init() override;
		void cleanup() override;
		void waitIdle() override;
		GraphicsBackend backend() const override { return GraphicsBackend::D3D11; }
		// Threads: handles looked up in HandlePools, what only the device's thread may do (the immediate context) queued
		// for it in a DeviceMailbox.
		const char* deviceName() const override { return m_deviceName.c_str(); }
		GpuMemory gpuMemory() const override {
			auto memory = RenderHardwareInterface::gpuMemory();
			memory.device = m_deviceMemory;
			return memory;
		}
		// Two, the driver renaming what the CPU writes: frames apart, a buffer the CPU reads back is copied out by then.
		// What other threads queued done; the frame's slot is the driver's to wait for (Present).
		void beginFrame() override;
		uint32_t frameInFlight() const override;
		uint32_t framesInFlight() const override { return 2; }

		PipelineHandle createGraphicsPipeline(const GraphicsPipelineDesc& desc) override;
		PipelineHandle createComputePipeline(const ComputePipelineDesc& desc) override;
		void destroyGraphicsPipeline(PipelineHandle pipeline) override;
		size_t reloadShaders() override;

		TextureHandle createTexture(const TextureDesc& desc, const void* data = nullptr) override;
		TextureHandle createTextureLevels(const TextureDesc& desc, const std::vector<const void*>& levels) override;
		void destroyTexture(TextureHandle texture) override;
		void exchangeTextures(TextureHandle texture, TextureHandle other) override;

		SamplerHandle createSampler(const SamplerDesc& desc) override;
		void destroySampler(SamplerHandle sampler) override;

		ShaderModuleHandle createShaderModule(const ShaderModuleDesc& desc) override;
		void destroyShaderModule(ShaderModuleHandle handle) override;

		FramebufferHandle createFramebuffer(const FramebufferDesc& desc) override;
		void destroyFramebuffer(FramebufferHandle framebuffer) override;

		BufferHandle createBuffer(const BufferDesc& desc, const void* initialData = nullptr) override;
		void destroyBuffer(BufferHandle handle) override;
		void updateBuffer(BufferHandle handle, size_t offset = 0, size_t size = 0, const void* data = nullptr) override;
		void* mapBuffer(BufferHandle handle, MapMode mode) override;
		void unmapBuffer(BufferHandle handle) override;
		TransientAllocation allocTransient(size_t size) override;

		RenderPassHandle createRenderPass(const RenderPassDesc& desc) override;
		void destroyRenderPass(RenderPassHandle renderPass) override;

		DescriptorSetLayoutHandle createDescriptorSetLayout(const DescriptorSetLayoutDesc& desc) override;
		void destroyDescriptorSetLayout(DescriptorSetLayoutHandle layout) override;
		DescriptorSetHandle allocateDescriptorSet(DescriptorSetLayoutHandle layout) override;
		void freeDescriptorSet(DescriptorSetHandle set) override;
		void updateDescriptorSets(const std::vector<WriteDescriptor>& writes) override;

		CommandListHandle beginCommandList(CommandListType type) override;
		void endCommandList(CommandListHandle cmd) override;
		void cmdBeginRenderPass(CommandListHandle cmd, const RenderPassBeginInfo& beginInfo) override;
		void cmdEndRenderPass(CommandListHandle cmd) override;
		void cmdBindPipeline(CommandListHandle cmd, PipelineHandle pipeline) override;
		void cmdBindVertexBuffer(CommandListHandle cmd, uint32_t slot, BufferHandle handle, uint32_t offset = 0) override;
		void cmdBindIndexBuffer(CommandListHandle cmd, BufferHandle handle, IndexType type, uint32_t offset = 0) override;
		void cmdBindDescriptorSets(CommandListHandle cmd, PipelineHandle layout, uint32_t firstSet, const DescriptorSetHandle* sets, uint32_t setCount,
			const uint32_t* dynamicOffsets = nullptr, uint32_t dynamicOffsetCount = 0) override;
		void cmdPushConstants(CommandListHandle cmd, PipelineHandle pipeline, ShaderStage stages, const void* data, uint32_t size) override;
		void cmdDraw(CommandListHandle cmd, uint32_t vertexCount, uint32_t instanceCount = 1, uint32_t firstVertex = 0, uint32_t firstInstance = 0) override;
		void cmdDrawIndexed(CommandListHandle cmd, uint32_t indexCount, uint32_t instanceCount = 1, uint32_t firstIndex = 0, int32_t vertexOffset = 0, uint32_t firstInstance = 0) override;
		void cmdDrawIndirect(CommandListHandle cmd, BufferHandle buffer, size_t offset = 0, uint32_t drawCount = 1, uint32_t stride = 16) override;
		void cmdDrawIndexedIndirect(CommandListHandle cmd, BufferHandle buffer, size_t offset = 0, uint32_t drawCount = 1, uint32_t stride = 20) override;
		void cmdDrawIndexedIndirectCount(CommandListHandle cmd, BufferHandle buffer, size_t offset, BufferHandle countBuffer, size_t countOffset, uint32_t maxDrawCount, uint32_t stride = 20) override;
		void cmdDispatch(CommandListHandle cmd, uint32_t groupCountX, uint32_t groupCountY = 1, uint32_t groupCountZ = 1) override;
		void cmdDispatchIndirect(CommandListHandle cmd, BufferHandle buffer, size_t offset = 0) override;
		void cmdBlit(CommandListHandle cmd, FramebufferHandle src, FramebufferHandle dst, BlitMask mask = BlitMask::Color, BlitFilter filter = BlitFilter::Nearest) override;
		void cmdSetScissor(CommandListHandle cmd, int32_t x, int32_t y, uint32_t width, uint32_t height) override;
		void cmdSetDepthBias(CommandListHandle cmd, float constant, float slope, float clamp) override;
		void cmdPipelineBarrier(CommandListHandle cmd, const PipelineBarrier& barrier) override;
		void cmdUpdateBuffer(CommandListHandle cmd, BufferHandle handle, size_t offset, size_t size, const void* data) override;
		void cmdCopyBuffer(CommandListHandle cmd, BufferHandle src, BufferHandle dst, size_t srcOffset, size_t dstOffset, size_t size) override;
		void cmdCopyTexture(CommandListHandle cmd, TextureHandle src, TextureHandle dst, const TextureCopy* copies, size_t count) override;
		void cmdBeginRegion(CommandListHandle cmd, const char* name) override;
		void cmdEndRegion(CommandListHandle cmd) override;

		void submit(CommandListHandle list) override;
		void present() override;
		void setPresentBlitSource(TextureHandle texture, SamplerHandle sampler) override;
		TextureHandle presentSourceTexture() const override { return m_presentSource; }
		double lastGpuMs() const override { return m_lastGpuMs; }
		bool timesGpu() const override;

		void updateTexture(TextureHandle tex, uint32_t x, uint32_t y, uint32_t w, uint32_t h, TextureFormat fmt, const void* data, uint32_t mip = 0, uint32_t layer = 0) override;
		void updateCubeFace(TextureHandle tex, uint32_t face, uint32_t mip, const void* data) override;
		uint64_t getNativeTextureId(TextureHandle tex) const override;

	protected:
		void writeGpuMark(CommandListHandle cmd, const char* label, bool endsPass) override;
		bool readTexture(TextureHandle tex, std::vector<uint8_t>& rgba, int& width, int& height, uint32_t layer) override;

	private:
		struct Impl;
		std::unique_ptr<Impl> m;
		std::string m_deviceName;
		uint64_t m_deviceMemory = 0; // GpuMemory::device
		TextureHandle m_presentSource{};
		double m_lastGpuMs = 0.0;
	};
}
#endif
