#ifdef _WIN32
#include "rhi/D3D12RHIImpl.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3native.h>

#include "rhi/GraphicsLost.h"

namespace SFE::Render {
	using d12::ComPtr;

	namespace {
		// Full screen, one triangle: its texture coordinate (0, 0) at the target's first texel in memory, the rest scaled
		// and moved by the parameters, so a blit copies memory as it lies and the present turns it over.
		constexpr const char* kBlitVs = R"(
cbuffer Blit : register(b0) { float4 uvScaleOffset; };
struct VOut { float4 position : SV_Position; float2 uv : TEXCOORD0; };
VOut main(uint id : SV_VertexID) {
	const float2 p = float2((id << 1) & 2, id & 2);
	VOut o;
	o.position = float4(p * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
	o.uv = p * uvScaleOffset.xy + uvScaleOffset.zw;
	return o;
}
)";
		constexpr const char* kBlitPs = R"(
Texture2D<float4> source : register(t0);
SamplerState sourceSampler : register(s0);
float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target { return source.SampleLevel(sourceSampler, uv, 0.0); }
)";
		// The present, as Vulkan's: the colour without its alpha.
		constexpr const char* kBlitOpaquePs = R"(
Texture2D<float4> source : register(t0);
SamplerState sourceSampler : register(s0);
float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target { return float4(source.SampleLevel(sourceSampler, uv, 0.0).rgb, 1.0); }
)";
		constexpr const char* kBlitDepthPs = R"(
Texture2D<float> source : register(t0);
SamplerState sourceSampler : register(s0);
float main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Depth { return source.SampleLevel(sourceSampler, uv, 0.0); }
)";
		// Indirect records, `maxDraws` of them from `argsOffset` a `stride` apart, each written `outStride` apart after the
		// draw's base vertex and instance, which the command signature puts in the root constants the vertex shader reads
		// them from (SPIRV_Cross_VertexInfo); those past the count (when `counted`) left with no instances.
		constexpr const char* kIndirectPrepCs = R"(
ByteAddressBuffer args : register(t0);
ByteAddressBuffer countBuffer : register(t1);
RWByteAddressBuffer outArgs : register(u0);
cbuffer Params : register(b0) { uint argsOffset; uint stride; uint countOffset; uint maxDraws; uint indexed; uint counted; uint pad; uint outStride; };
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
	const uint i = id.x;
	if (i >= maxDraws) {
		return;
	}
	const uint count = counted != 0 ? min(countBuffer.Load(countOffset), maxDraws) : maxDraws;
	const uint src = argsOffset + i * stride;
	uint4 head = uint4(args.Load(src), args.Load(src + 4), args.Load(src + 8), args.Load(src + 12));
	const uint last = indexed != 0 ? args.Load(src + 16) : 0;
	if (i >= count) {
		head.y = 0;
	}
	const uint baseVertex = indexed != 0 ? head.w : head.z;
	const uint baseInstance = indexed != 0 ? last : head.w;
	const uint dst = i * outStride;
	outArgs.Store2(dst, uint2(baseVertex, baseInstance));
	outArgs.Store4(dst + 8, head);
	if (indexed != 0) {
		outArgs.Store(dst + 24, last);
	}
}
)";

		bool envFlag(const char* name) {
			char* value = nullptr;
			size_t length = 0;
			if (_dupenv_s(&value, &length, name) != 0 || !value) {
				return false;
			}
			const bool on = value[0] != '\0' && value[0] != '0';
			free(value);
			return on;
		}

		std::string narrow(const wchar_t* text) {
			const int bytes = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
			if (bytes <= 1) {
				return {};
			}
			std::string out(static_cast<size_t>(bytes - 1), '\0');
			WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), bytes, nullptr, nullptr);
			return out;
		}

	}

	ComPtr<ID3D12RootSignature> d12::makeRootSignature(ID3D12Device* device, const D3D12_ROOT_SIGNATURE_DESC& desc, const char* what) {
		ComPtr<ID3DBlob> blob;
		ComPtr<ID3DBlob> error;
		if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error))) {
			RhiLog::error("D3D12RHI: the root signature of %s does not serialize: %s", what,
				error ? static_cast<const char*>(error->GetBufferPointer()) : "");
			return {};
		}
		ComPtr<ID3D12RootSignature> root;
		if (FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)))) {
			RhiLog::error("D3D12RHI: the root signature of %s could not be made", what);
			return {};
		}
		return root;
	}

	D3D12RHI::D3D12RHI() : m(std::make_unique<Impl>(*this)) {}
	D3D12RHI::~D3D12RHI() {
		cleanup();
	}

	void D3D12RHI::Impl::checkHr(const HRESULT hr, const char* what) {
		if (SUCCEEDED(hr)) {
			return;
		}
		if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG) {
			if (!isGraphicsLost()) {
				const HRESULT reason = device ? device->GetDeviceRemovedReason() : hr;
				RhiLog::error("D3D12RHI: the device is lost at %s (0x%08lX, reason 0x%08lX)", what, static_cast<unsigned long>(hr),
					static_cast<unsigned long>(reason));
				graphicsLost();
			}
			return;
		}
		RhiLog::error("D3D12RHI: %s failed (0x%08lX)", what, static_cast<unsigned long>(hr));
	}

	bool D3D12RHI::Impl::createDevice() {
		const bool debug = envFlag("SFE_D3D_DEBUG");
		bool debugLayer = false;
		if (debug) {
			ComPtr<ID3D12Debug> layer;
			if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&layer)))) {
				layer->EnableDebugLayer();
				debugLayer = true;
			}
			else {
				RhiLog::warning("D3D12RHI: no debug layer (Graphics Tools not installed); running without it");
			}
		}
		if (FAILED(CreateDXGIFactory2(debugLayer ? DXGI_CREATE_FACTORY_DEBUG : 0u, IID_PPV_ARGS(&factory)))
			&& FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) {
			RhiLog::fatal("D3D12RHI: no DXGI factory");
			return false;
		}
		ComPtr<IDXGIAdapter1> adapter;
		ComPtr<IDXGIFactory6> factory6;
		if (SUCCEEDED(factory.As(&factory6))) {
			factory6->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter));
		}
		if (!adapter) {
			factory->EnumAdapters1(0, &adapter);
		}
		const HRESULT hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device));
		if (FAILED(hr)) {
			RhiLog::fatal("D3D12RHI: no Direct3D 12 device (0x%08lX)", static_cast<unsigned long>(hr));
			return false;
		}
		if (adapter) {
			DXGI_ADAPTER_DESC1 desc{};
			adapter->GetDesc1(&desc);
			rhi.m_deviceName = narrow(desc.Description);
			rhi.m_deviceMemory = desc.DedicatedVideoMemory;
		}
		D3D12_FEATURE_DATA_D3D12_OPTIONS16 options16{};
		dynamicDepthBias = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS16, &options16, sizeof(options16)))
			&& options16.DynamicDepthBiasSupported;
		RhiLog::info("D3D12RHI: depth bias %s", dynamicDepthBias ? "set on the list" : "in each pipeline state object");
		ComPtr<IDXGIFactory5> factory5;
		if (SUCCEEDED(factory.As(&factory5))) {
			BOOL allow = FALSE;
			if (SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof(allow)))) {
				tearing = allow == TRUE;
			}
		}
		if (debugLayer && SUCCEEDED(device.As(&infoQueue))) {
			D3D12_MESSAGE_SEVERITY quiet[] = { D3D12_MESSAGE_SEVERITY_INFO, D3D12_MESSAGE_SEVERITY_MESSAGE };
			// Targets cleared to a colour they were not made for (no target is made for one), and a fragment shader
			// writing an output no target takes, as a depth pre-pass's does: what OpenGL and Vulkan take without a word.
			D3D12_MESSAGE_ID ids[] = {
				D3D12_MESSAGE_ID_CLEARRENDERTARGETVIEW_MISMATCHINGCLEARVALUE,
				D3D12_MESSAGE_ID_CLEARDEPTHSTENCILVIEW_MISMATCHINGCLEARVALUE,
				D3D12_MESSAGE_ID_CREATEGRAPHICSPIPELINESTATE_RENDERTARGETVIEW_NOT_SET,
			};
			D3D12_INFO_QUEUE_FILTER filter{};
			filter.DenyList.NumSeverities = static_cast<UINT>(std::size(quiet));
			filter.DenyList.pSeverityList = quiet;
			filter.DenyList.NumIDs = static_cast<UINT>(std::size(ids));
			filter.DenyList.pIDList = ids;
			infoQueue->PushStorageFilter(&filter);
			infoQueue->SetMessageCountLimit(4096);
			// Told by drainMessages, never by stopping: with no debugger the layer's stop is an exception in the middle of
			// the call that raised it, which takes the program down there.
			for (const auto severity : { D3D12_MESSAGE_SEVERITY_CORRUPTION, D3D12_MESSAGE_SEVERITY_ERROR, D3D12_MESSAGE_SEVERITY_WARNING }) {
				infoQueue->SetBreakOnSeverity(severity, FALSE);
			}
		}

		D3D12_COMMAND_QUEUE_DESC queueDesc{};
		queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
		if (FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)))
			|| FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
			RhiLog::fatal("D3D12RHI: no command queue");
			return false;
		}
		queueDesc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
		if (computeQueueRefused() || FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&besideQueue)))
			|| FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&besideFence)))) {
			besideQueue.Reset();
		}
		fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		RhiLog::info("D3D12RHI: %s%s, %s", rhi.m_deviceName.c_str(), infoQueue ? " (debug layer)" : "",
			besideQueue ? "a compute queue beside the drawing's" : "no compute queue of its own: all work on the drawing's");
		return true;
	}

	void D3D12RHI::Impl::drainMessages() {
		if (!infoQueue) {
			return;
		}
		const UINT64 count = infoQueue->GetNumStoredMessages();
		for (UINT64 i = 0; i < count; ++i) {
			SIZE_T length = 0;
			if (FAILED(infoQueue->GetMessage(i, nullptr, &length)) || length == 0) {
				continue;
			}
			std::vector<uint8_t> storage(length);
			auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
			if (FAILED(infoQueue->GetMessage(i, message, &length))) {
				continue;
			}
			const std::string text(message->pDescription, message->DescriptionByteLength > 0 ? message->DescriptionByteLength - 1 : 0);
			if (message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION || message->Severity == D3D12_MESSAGE_SEVERITY_ERROR) {
				RhiLog::fatal("D3D validation: %s", text.c_str());
			}
			else {
				RhiLog::warning("D3D validation warning: %s", text.c_str());
			}
		}
		infoQueue->ClearStoredMessages();
	}

	bool D3D12RHI::Impl::createFixedObjects() {
		// One the frames cannot do without, made or the start stopped here.
		const auto made = [this](const HRESULT hr, const char* what) {
			checkHr(hr, what);
			if (FAILED(hr)) {
				RhiLog::fatal("D3D12RHI: %s could not be made (0x%08lX)", what, static_cast<unsigned long>(hr));
				return false;
			}
			return true;
		};
		cpuViews.init(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		cpuSamplers.init(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
		rtvPool.init(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
		dsvPool.init(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_DSV);

		D3D12_DESCRIPTOR_HEAP_DESC heap{};
		heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		heap.NumDescriptors = d12::kGpuViews;
		heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
		if (!made(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&gpuViews)), "the shader-visible views")) {
			return false;
		}
		heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
		heap.NumDescriptors = d12::kGpuSamplers;
		if (!made(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&gpuSamplers)), "the shader-visible samplers")) {
			return false;
		}
		viewIncrement = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		samplerIncrement = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
		viewCpuStart = gpuViews->GetCPUDescriptorHandleForHeapStart();
		viewGpuStart = gpuViews->GetGPUDescriptorHandleForHeapStart();
		samplerCpuStart = gpuSamplers->GetCPUDescriptorHandleForHeapStart();
		samplerGpuStart = gpuSamplers->GetGPUDescriptorHandleForHeapStart();
		viewRing.reset(d12::kGpuViews);

		// The blits' samplers, at the start of the shader-visible ones for good: point and linear, clamped.
		D3D12_SAMPLER_DESC sampler{};
		sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
		sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
		sampler.MaxLOD = D3D12_FLOAT32_MAX;
		sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
		device->CreateSampler(&sampler, gpuSamplerCpu(0));
		sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
		device->CreateSampler(&sampler, gpuSamplerCpu(1));
		defaultSampler = cpuSamplers.alloc();
		device->CreateSampler(&sampler, defaultSampler);

		// What an unbound slot reads: zeros.
		nullTexture = cpuViews.alloc();
		D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srv.Texture2D.MipLevels = 1;
		device->CreateShaderResourceView(nullptr, &srv, nullTexture);
		nullBuffer = cpuViews.alloc();
		srv = {};
		srv.Format = DXGI_FORMAT_R32_TYPELESS;
		srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srv.Buffer.NumElements = 1;
		srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
		device->CreateShaderResourceView(nullptr, &srv, nullBuffer);
		nullBufferUav = cpuViews.alloc();
		D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = DXGI_FORMAT_R32_TYPELESS;
		uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		uav.Buffer.NumElements = 1;
		uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
		device->CreateUnorderedAccessView(nullptr, nullptr, &uav, nullBufferUav);
		{
			const D3D12_HEAP_PROPERTIES props{ D3D12_HEAP_TYPE_DEFAULT };
			D3D12_RESOURCE_DESC desc{};
			desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			desc.Width = d12::kConstantAlign;
			desc.Height = 1;
			desc.DepthOrArraySize = 1;
			desc.MipLevels = 1;
			desc.SampleDesc.Count = 1;
			desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			if (!made(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
					IID_PPV_ARGS(&zeroConstants)), "the empty constants")) {
				return false;
			}
			nullConstants = cpuViews.alloc();
			const D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{ zeroConstants->GetGPUVirtualAddress(), static_cast<UINT>(d12::kConstantAlign) };
			device->CreateConstantBufferView(&cbv, nullConstants);
			desc.Width = d12::kConstantScratch;
			for (auto* each : { &scratch, &besideScratch }) {
				if ((each == &scratch || besideQueue) && !made(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc,
						D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&each->constants)), "the constants' scratch")) {
					return false;
				}
			}
		}

		if (!makeUpload(d12::kUploadBytes, upload)) {
			RhiLog::fatal("D3D12RHI: no upload memory");
			return false;
		}
		uploadRing.reset(upload.capacity);
		offThreadUploads = std::make_unique<UploadArena>(4u << 20,
			[this](const size_t size, UploadArena::Chunk& out) {
				d12::UploadBuffer own;
				if (!makeUpload(size, own)) {
					return false;
				}
				out.data = own.data;
				out.size = own.capacity;
				out.native = own.resource.Detach();
				return true;
			},
			[](UploadArena::Chunk& chunk) { static_cast<ID3D12Resource*>(chunk.native)->Release(); });

		// The blits: a texture, its sampler and four constants.
		{
			D3D12_DESCRIPTOR_RANGE texture{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
			D3D12_DESCRIPTOR_RANGE samplerRange{ D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 0, 0, 0 };
			D3D12_ROOT_PARAMETER params[3]{};
			params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
			params[0].Constants = { 0, 0, 4 };
			params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
			params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
			params[1].DescriptorTable = { 1, &texture };
			params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
			params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
			params[2].DescriptorTable = { 1, &samplerRange };
			params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
			D3D12_ROOT_SIGNATURE_DESC desc{ 3, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
			blitRoot = d12::makeRootSignature(device.Get(), desc, "the blit");
		}
		// The indirect records' copy: eight constants, two buffers read, one written.
		{
			D3D12_ROOT_PARAMETER params[4]{};
			params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
			params[0].Constants = { 0, 0, 8 };
			params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
			params[1].Descriptor = { 0, 0 };
			params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
			params[2].Descriptor = { 1, 0 };
			params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
			params[3].Descriptor = { 0, 0 };
			for (auto& param : params) {
				param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
			}
			D3D12_ROOT_SIGNATURE_DESC desc{ 4, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
			prepRoot = d12::makeRootSignature(device.Get(), desc, "the indirect records' copy");
		}
		if (!blitRoot || !prepRoot) {
			RhiLog::fatal("D3D12RHI: the blit's or the indirect records' copy's root signature could not be made");
			return false;
		}

		std::string error;
		const auto shader = [&](const char* source, const ShaderStage stage, const char* name) {
			auto code = D3DShader::compile(source, stage, 60, name, cacheDir, error);
			if (code.empty()) {
				RhiLog::fatal("D3D12RHI: %s does not compile: %s", name, error.c_str());
			}
			return code;
		};
		blitVs = shader(kBlitVs, ShaderStage::Vertex, "d3d12_blit.vs");
		blitPs = shader(kBlitPs, ShaderStage::Fragment, "d3d12_blit.fs");
		blitOpaquePs = shader(kBlitOpaquePs, ShaderStage::Fragment, "d3d12_present.fs");
		blitDepthPs = shader(kBlitDepthPs, ShaderStage::Fragment, "d3d12_blit_depth.fs");
		const auto prep = shader(kIndirectPrepCs, ShaderStage::Compute, "d3d12_indirect.cs");
		if (blitVs.empty() || blitPs.empty() || blitOpaquePs.empty() || blitDepthPs.empty() || prep.empty()) {
			return false;
		}
		{
			D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
			desc.pRootSignature = prepRoot.Get();
			desc.CS = { prep.data(), prep.size() };
			if (!made(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&prepPso)), "the indirect records' copy")) {
				return false;
			}
		}

		// Timestamps: a frame's start, end and marks, for each frame being timed.
		UINT64 frequency = 0;
		if (SUCCEEDED(queue->GetTimestampFrequency(&frequency)) && frequency > 0) {
			ticksPerMs = static_cast<double>(frequency) / 1000.0;
			if (besideQueue && SUCCEEDED(besideQueue->GetTimestampFrequency(&frequency))) {
				besideTicksPerMs = static_cast<double>(frequency) / 1000.0;
			}
			const UINT perFrame = kTimingQueries;
			D3D12_QUERY_HEAP_DESC queries{ D3D12_QUERY_HEAP_TYPE_TIMESTAMP, perFrame * d12::kTimingFrames, 0 };
			if (SUCCEEDED(device->CreateQueryHeap(&queries, IID_PPV_ARGS(&timestamps)))) {
				const D3D12_HEAP_PROPERTIES props{ D3D12_HEAP_TYPE_READBACK };
				D3D12_RESOURCE_DESC desc{};
				desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
				desc.Width = sizeof(uint64_t) * perFrame * d12::kTimingFrames;
				desc.Height = 1;
				desc.DepthOrArraySize = 1;
				desc.MipLevels = 1;
				desc.SampleDesc.Count = 1;
				desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
				void* mapped = nullptr;
				if (SUCCEEDED(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
					IID_PPV_ARGS(&timestampReadback))) && SUCCEEDED(timestampReadback->Map(0, nullptr, &mapped))) {
					timestampData = static_cast<const uint64_t*>(mapped);
				}
				else {
					timestamps.Reset();
				}
			}
		}
		return true;
	}

	bool D3D12RHI::init() {
		bindDeviceThread();
		if (m->device) {
			return true;
		}
		if (const RhiHost* h = host()) {
			m->cacheDir = h->shaderCacheDir();
		}
		if (!D3DShader::dxcAvailable()) {
			RhiLog::fatal("D3D12RHI: no DXC (dxcompiler.dll and dxil.dll) beside the executable or in the Windows SDK");
			return false;
		}
		if (!m->createDevice()) {
			return false;
		}
		const bool made = m->createFixedObjects();
		m->drainMessages();
		return made;
	}

	// ---- Lists, fences, what the GPU still reads ----

	D3D12_GPU_DESCRIPTOR_HANDLE D3D12RHI::Impl::gpuView(const size_t slot) const {
		return { viewGpuStart.ptr + slot * viewIncrement };
	}
	D3D12_CPU_DESCRIPTOR_HANDLE D3D12RHI::Impl::gpuViewCpu(const size_t slot) const {
		return { viewCpuStart.ptr + slot * viewIncrement };
	}
	D3D12_GPU_DESCRIPTOR_HANDLE D3D12RHI::Impl::gpuSampler(const uint32_t slot) const {
		return { samplerGpuStart.ptr + static_cast<UINT64>(slot) * samplerIncrement };
	}
	D3D12_CPU_DESCRIPTOR_HANDLE D3D12RHI::Impl::gpuSamplerCpu(const uint32_t slot) const {
		return { samplerCpuStart.ptr + static_cast<SIZE_T>(slot) * samplerIncrement };
	}

	size_t D3D12RHI::Impl::allocViews(const uint32_t count) {
		size_t slot = viewRing.alloc(count, 1);
		if (slot == SIZE_MAX) {
			collect();
			slot = viewRing.alloc(count, 1);
		}
		while (slot == SIZE_MAX && viewRing.inFlight()) {
			waitFence(viewRing.oldestFence());
			collect();
			slot = viewRing.alloc(count, 1);
		}
		if (slot == SIZE_MAX) {
			RhiLog::error("D3D12RHI: one list takes more than the %u shader-visible views there are", d12::kGpuViews);
		}
		return slot;
	}

	bool D3D12RHI::Impl::openList(const D3D12_COMMAND_LIST_TYPE type, std::deque<Allocator>& from, ID3D12Fence* done,
		ComPtr<ID3D12GraphicsCommandList>& into, ComPtr<ID3D12CommandAllocator>& allocator)
	{
		allocator.Reset();
		if (!from.empty() && from.front().fence <= done->GetCompletedValue()) {
			allocator = from.front().allocator;
			from.pop_front();
			allocator->Reset();
		}
		else if (FAILED(device->CreateCommandAllocator(type, IID_PPV_ARGS(&allocator)))) {
			RhiLog::fatal("D3D12RHI: no command allocator");
			return false;
		}
		if (into) {
			into->Reset(allocator.Get(), nullptr);
		}
		else if (FAILED(device->CreateCommandList(0, type, allocator.Get(), nullptr, IID_PPV_ARGS(&into)))) {
			RhiLog::fatal("D3D12RHI: no command list");
			return false;
		}
		ID3D12DescriptorHeap* heaps[] = { gpuViews.Get(), gpuSamplers.Get() };
		into->SetDescriptorHeaps(2, heaps);
		return true;
	}

	void D3D12RHI::Impl::beginList() {
		if (listOpen || !device || !openList(D3D12_COMMAND_LIST_TYPE_DIRECT, allocators, fence.Get(), list, listAllocator)) {
			return;
		}
		if (dynamicDepthBias && !list9 && FAILED(list.As(&list9))) {
			dynamicDepthBias = false;
		}
		listOpen = true;
		regionDepth = 0;
		resetReplayState();
	}

	uint64_t D3D12RHI::Impl::executeList() {
		if (!listOpen) {
			return fenceValue;
		}
		flushBarriers();
		while (regionDepth > 0) {
			list->EndEvent();
			--regionDepth;
		}
		const HRESULT closed = list->Close();
		checkHr(closed, "closing a command list");
		if (SUCCEEDED(closed)) {
			ID3D12CommandList* lists[] = { list.Get() };
			queue->ExecuteCommandLists(1, lists);
		}
		++fenceValue;
		checkHr(queue->Signal(fence.Get(), fenceValue), "Signal");
		allocators.push_back({ listAllocator, fenceValue });
		listAllocator.Reset();
		listOpen = false;
		// Buffers go back to the common state when a list is done with them, and the next list takes them from there.
		buffers.forEachLive([](uint32_t, d12::Buffer& buffer) {
			if (!buffer.upload) {
				buffer.state = D3D12_RESOURCE_STATE_COMMON;
			}
		});
		scratch.executed();
		indirectScratchState = D3D12_RESOURCE_STATE_COMMON;
		if (besideOpen) {
			return fenceValue; // the work beside may read past this fence: all of it with the list past the join
		}
		uploadRing.close(fenceValue);
		viewRing.close(fenceValue);
		for (auto& resource : retireWithNext) {
			graveyard.push_back({ std::move(resource), fenceValue });
		}
		retireWithNext.clear();
		return fenceValue;
	}

	void D3D12RHI::Impl::waitFence(const uint64_t value) {
		if (!fence || fence->GetCompletedValue() >= value || isGraphicsLost()) {
			return;
		}
		if (SUCCEEDED(fence->SetEventOnCompletion(value, fenceEvent))) {
			// A lost device signals nothing: waited for a while, then given up.
			if (WaitForSingleObject(fenceEvent, 10000) == WAIT_TIMEOUT) {
				checkHr(device->GetDeviceRemovedReason(), "waiting for the GPU");
			}
		}
	}

	void D3D12RHI::Impl::collect() {
		if (!fence) {
			return;
		}
		const uint64_t done = fence->GetCompletedValue();
		while (!graveyard.empty() && graveyard.front().fence <= done) {
			graveyard.pop_front();
		}
		uploadRing.retire(done);
		viewRing.retire(done);
		transientRing.retire(done);
		if (offThreadUploads) {
			offThreadUploads->collect(done);
		}
	}

	void D3D12RHI::Impl::retire(ComPtr<IUnknown> object) {
		if (!object) {
			return;
		}
		if (besideOpen) {
			retireWithNext.push_back(std::move(object));
			return;
		}
		// The next list executed is signalled past everything recorded so far.
		graveyard.push_back({ std::move(object), fenceValue + 1 });
	}

	void D3D12RHI::Impl::flush() {
		const uint64_t value = executeList();
		waitFence(value);
		collect();
	}

	void D3D12RHI::Impl::waitIdle() {
		if (!device) {
			return;
		}
		flush();
	}

	void D3D12RHI::waitIdle() {
		m->mailbox.drain();
		m->waitIdle();
	}

	void D3D12RHI::cleanup() {
		std::unique_ptr<Impl> old;
		{
			if (!m->device) {
				return;
			}
			m->mailbox.drain();
			m->waitIdle();
			m->drainMessages();
			m->graveyard.clear();
			m->offThreadUploads.reset();
			if (m->fenceEvent) {
				CloseHandle(m->fenceEvent);
				m->fenceEvent = nullptr;
			}
			old = std::move(m);
			m = std::make_unique<Impl>(*this);
			m_presentSource = {};
		}
		old.reset();
	}

	// ---- The window ----

	void D3D12RHI::Impl::releaseSwapchainBuffers() {
		for (uint32_t i = 0; i < d12::kSwapBuffers; ++i) {
			backbuffers[i].Reset();
			if (backbufferRtvs[i].ptr) {
				rtvPool.free(backbufferRtvs[i]);
				backbufferRtvs[i] = {};
			}
		}
	}

	bool D3D12RHI::Impl::ensureSwapchain(const RhiSurface& surface) {
		const int width = surface.backbufferWidth > 0 ? surface.backbufferWidth : surface.width;
		const int height = surface.backbufferHeight > 0 ? surface.backbufferHeight : surface.height;
		if (width <= 0 || height <= 0) {
			return false; // minimized
		}
		const UINT flags = tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u;
		if (!swapchain) {
			hwnd = glfwGetWin32Window(surface.window);
			if (!hwnd) {
				return false;
			}
			DXGI_SWAP_CHAIN_DESC1 desc{};
			desc.Width = static_cast<UINT>(width);
			desc.Height = static_cast<UINT>(height);
			desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
			desc.SampleDesc.Count = 1;
			desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
			desc.BufferCount = d12::kSwapBuffers;
			desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
			desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
			desc.Flags = flags;
			ComPtr<IDXGISwapChain1> made;
			const HRESULT hr = factory->CreateSwapChainForHwnd(queue.Get(), hwnd, &desc, nullptr, nullptr, &made);
			if (FAILED(hr) || FAILED(made.As(&swapchain))) {
				checkHr(hr, "CreateSwapChainForHwnd");
				return false;
			}
			// The window's own keys: GLFW goes full screen, not DXGI.
			factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
			swapWidth = desc.Width;
			swapHeight = desc.Height;
		}
		else if (static_cast<UINT>(width) != swapWidth || static_cast<UINT>(height) != swapHeight) {
			flush();
			waitFence(fenceValue);
			releaseSwapchainBuffers();
			const HRESULT hr = swapchain->ResizeBuffers(0, static_cast<UINT>(width), static_cast<UINT>(height), DXGI_FORMAT_UNKNOWN, flags);
			if (FAILED(hr)) {
				checkHr(hr, "ResizeBuffers");
				return false;
			}
			swapWidth = static_cast<UINT>(width);
			swapHeight = static_cast<UINT>(height);
		}
		for (uint32_t i = 0; i < d12::kSwapBuffers; ++i) {
			if (backbuffers[i]) {
				continue;
			}
			if (FAILED(swapchain->GetBuffer(i, IID_PPV_ARGS(&backbuffers[i])))) {
				return false;
			}
			backbufferRtvs[i] = rtvPool.alloc();
			device->CreateRenderTargetView(backbuffers[i].Get(), nullptr, backbufferRtvs[i]);
		}
		return true;
	}

	ID3D12PipelineState* D3D12RHI::Impl::blitPso(const int kind, const DXGI_FORMAT format, const uint32_t samples) {
		const uint64_t key = static_cast<uint64_t>(kind) | (static_cast<uint64_t>(format) << 8) | (static_cast<uint64_t>(samples) << 24);
		auto& pso = blitPsos[key];
		if (pso) {
			return pso.Get();
		}
		const auto& ps = kind == 2 ? blitDepthPs : kind == 1 ? blitOpaquePs : blitPs;
		if (!blitRoot || blitVs.empty() || ps.empty()) {
			return nullptr;
		}
		D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
		desc.pRootSignature = blitRoot.Get();
		desc.VS = { blitVs.data(), blitVs.size() };
		desc.PS = { ps.data(), ps.size() };
		desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		desc.SampleMask = UINT_MAX;
		desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		desc.RasterizerState.DepthClipEnable = TRUE;
		desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		desc.SampleDesc.Count = (std::max)(1u, samples);
		if (kind == 2) {
			desc.DepthStencilState.DepthEnable = TRUE;
			desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
			desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
			desc.DSVFormat = format;
		}
		else {
			desc.NumRenderTargets = 1;
			desc.RTVFormats[0] = format;
		}
		checkHr(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso)), "a blit's pipeline");
		return pso.Get();
	}

	void D3D12RHI::Impl::drawFullscreen(const D3D12_CPU_DESCRIPTOR_HANDLE srv, const int kind, const DXGI_FORMAT format, const bool flip,
		const bool linear, const uint32_t width, const uint32_t height)
	{
		beginList();
		auto* pso = blitPso(kind, format, 1);
		const size_t slot = allocViews(1);
		if (!pso || slot == SIZE_MAX) {
			return;
		}
		flushBarriers();
		device->CopyDescriptorsSimple(1, gpuViewCpu(slot), srv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		list->SetGraphicsRootSignature(blitRoot.Get());
		list->SetPipelineState(pso);
		list->SetGraphicsRootDescriptorTable(1, gpuView(slot));
		list->SetGraphicsRootDescriptorTable(2, gpuSampler(linear ? 1u : 0u));
		const float params[4] = { 1.f, flip ? -1.f : 1.f, 0.f, flip ? 1.f : 0.f };
		list->SetGraphicsRoot32BitConstants(0, 4, params, 0);
		list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		const D3D12_VIEWPORT viewport{ 0.f, 0.f, static_cast<float>(width), static_cast<float>(height), 0.f, 1.f };
		const D3D12_RECT all{ 0, 0, static_cast<LONG>(width), static_cast<LONG>(height) };
		list->RSSetViewports(1, &viewport);
		list->RSSetScissorRects(1, &all);
		list->DrawInstanced(3, 1, 0, 0);
		// What a replay had set is set again by its next draw.
		resetReplayState();
	}

	void D3D12RHI::present() {
		if (!m->device) {
			return;
		}
		m->mailbox.drain();
		m->endFrameTiming();
		const RhiSurface surface = hostSurface();
		const bool show = surface.window && hostPresentsToScreen() && surface.visible;
		bool presented = false;
		if (show && m->ensureSwapchain(surface)) {
			m->beginList();
			const UINT index = m->swapchain->GetCurrentBackBufferIndex();
			ID3D12Resource* target = m->backbuffers[index].Get();
			D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_PRESENT;
			m->rawState(target, state, D3D12_RESOURCE_STATE_RENDER_TARGET);
			auto* source = D3DCommon::live(m->textures, m_presentSource.id);
			if (source && source->resource && source->desc.sampleCount <= 1) {
				m->textureState(*source, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			}
			m->flushBarriers();
			m->list->OMSetRenderTargets(1, &m->backbufferRtvs[index], FALSE, nullptr);
			if (source && source->resource && source->desc.sampleCount <= 1) {
				m->drawFullscreen(source->srv, 1, DXGI_FORMAT_B8G8R8A8_UNORM, true, true, m->swapWidth, m->swapHeight);
			}
			else {
				const float black[4] = { 0.f, 0.f, 0.f, 1.f };
				m->list->ClearRenderTargetView(m->backbufferRtvs[index], black, 0, nullptr);
			}
			m->rawState(target, state, D3D12_RESOURCE_STATE_PRESENT);
			m->executeList();
			const HRESULT hr = m->swapchain->Present(0, m->tearing ? DXGI_PRESENT_ALLOW_TEARING : 0u);
			m->checkHr(hr, "Present");
			presented = true;
		}
		(void)presented;
		m->executeList();
		// The frame's end: its transient memory free once the GPU is past it.
		++m->fenceValue;
		m->checkHr(m->queue->Signal(m->fence.Get(), m->fenceValue), "Signal");
		m->transientRing.close(m->fenceValue);
		m->frameFence[m->frame] = m->fenceValue;
		for (const auto overflow : std::exchange(m->transientOverflow, {})) {
			m->destroyBufferNow(overflow.id);
		}
		if (m->transientBuffer && m->transientFrame * 2 > m->transientRing.capacity()) {
			// Too small for a frame: the next allocation makes one sized to the peak.
			m->destroyBufferNow(m->transientBuffer.id);
			m->transientBuffer = {};
		}
		m->transientPeak = (std::max)(m->transientPeak, m->transientFrame);
		m->transientFrame = 0;

		// The frame framesInFlight() back is waited for, as a present would wait.
		m->frame = (m->frame + 1) % d12::kFrames;
		m->waitFence(m->frameFence[m->frame]);
		m->collect();
		m->readTiming();
		m->drainMessages();
	}

	uint32_t D3D12RHI::frameInFlight() const {
		return m->frame;
	}

	void D3D12RHI::beginFrame() {
		m->mailbox.drain();
	}

	void D3D12RHI::setPresentBlitSource(const TextureHandle texture, SamplerHandle) {
		m_presentSource = texture;
	}

	// ---- GPU timing ----

	// Where the queue can time (its timestamp heap was made).
	bool D3D12RHI::timesGpu() const {
		return m && m->timestamps;
	}

	void D3D12RHI::Impl::beginFrameTiming() {
		if (frameOpen || !timestamps) {
			return;
		}
		beginList();
		auto& t = timing[timingSlot];
		const UINT base = timingSlot * kTimingQueries;
		list->EndQuery(timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, base);
		t.markCount = 0;
		t.besideCount = 0;
		t.issued = false;
		frameOpen = true;
	}

	void D3D12RHI::Impl::markGpu(const char* label, const bool endsPass) {
		beginFrameTiming();
		if (!frameOpen) {
			return;
		}
		auto& t = timing[timingSlot];
		if (onBeside) {
			if (besideTicksPerMs > 0.0 && t.besideCount < kMaxBesideMarks) {
				list->EndQuery(timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, timingSlot * kTimingQueries + kTimingBeside + t.besideCount);
				t.besideLabels.resize((std::max)(t.besideLabels.size(), size_t{ t.besideCount } + 1));
				t.besideLabels[t.besideCount++] = { label, endsPass };
			}
			return;
		}
		if (t.markCount >= kMaxGpuMarks) {
			return;
		}
		const UINT base = timingSlot * kTimingQueries;
		list->EndQuery(timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, base + 2 + t.markCount);
		if (t.labels.size() <= t.markCount) {
			t.labels.resize(t.markCount + 1);
		}
		t.labels[t.markCount] = { label, endsPass };
		++t.markCount;
	}

	void D3D12RHI::Impl::endFrameTiming() {
		if (!frameOpen) {
			return;
		}
		beginList();
		auto& t = timing[timingSlot];
		const UINT base = timingSlot * kTimingQueries;
		list->EndQuery(timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, base + 1);
		list->ResolveQueryData(timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, base, 2 + t.markCount, timestampReadback.Get(),
			sizeof(uint64_t) * base);
		if (t.besideCount > 0) {
			list->ResolveQueryData(timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, base + kTimingBeside, t.besideCount, timestampReadback.Get(),
				sizeof(uint64_t) * (base + kTimingBeside));
		}
		// Resolved by the list now open, which the next signal follows.
		t.fence = fenceValue + 1;
		t.issued = true;
		frameOpen = false;
		timingSlot = (timingSlot + 1) % d12::kTimingFrames;
	}

	void D3D12RHI::Impl::readTiming() {
		if (!timestampData) {
			return;
		}
		// The oldest frame timed, which the GPU has had the frames since to finish: read if it has, never waited for.
		auto& old = timing[timingSlot];
		if (!old.issued || fence->GetCompletedValue() < old.fence) {
			return;
		}
		old.issued = false;
		const UINT base = timingSlot * kTimingQueries;
		const uint64_t start = timestampData[base];
		const uint64_t end = timestampData[base + 1];
		if (end <= start || ticksPerMs <= 0.0) {
			return;
		}
		rhi.m_lastGpuMs = static_cast<double>(end - start) / ticksPerMs;
		if (old.markCount == 0) {
			return;
		}
		std::vector<double> atMs(old.markCount);
		const uint64_t first = timestampData[base + 2];
		for (uint32_t mark = 0; mark < old.markCount; ++mark) {
			const uint64_t at = timestampData[base + 2 + mark];
			atMs[mark] = at >= first ? static_cast<double>(at - first) / ticksPerMs : 0.0;
		}
		rhi.publishGpuSpans(old.labels.data(), atMs.data(), old.markCount);
		if (old.besideCount > 1) {
			// By its own queue's clock: what lies between its marks, never against the drawing's.
			atMs.assign(old.besideCount, 0.0);
			const uint64_t* beside = timestampData + base + kTimingBeside;
			for (uint32_t mark = 0; mark < old.besideCount; ++mark) {
				atMs[mark] = beside[mark] >= beside[0] ? static_cast<double>(beside[mark] - beside[0]) / besideTicksPerMs : 0.0;
			}
			rhi.publishBesideSpans(old.besideLabels.data(), atMs.data(), old.besideCount);
		}
	}

	void D3D12RHI::writeGpuMark(const CommandListHandle cmd, const char* label, const bool endsPass) {
		m->rec.mark(cmd, label, endsPass);
	}

	// ---- Reading a texture back ----

	bool D3D12RHI::readTexture(const TextureHandle handle, std::vector<uint8_t>& rgba, int& width, int& height, const uint32_t layer) {
		m->mailbox.drain();
		auto* tex = D3DCommon::live(m->textures, handle.id);
		if (!tex || !tex->resource) {
			return false;
		}
		const auto& desc = tex->desc;
		if (desc.sampleCount > 1 || isBlockCompressed(desc.format)) {
			return false;
		}
		const bool volume = desc.dimension == TextureDimension::Tex3D;
		const uint32_t slices = volume ? (std::max)(1u, desc.depth) : tex->layers;
		const uint32_t slice = desc.dimension == TextureDimension::Tex2D ? 0u : layer;
		if (slice >= slices) {
			return false;
		}
		width = static_cast<int>(desc.width);
		height = static_cast<int>(desc.height);
		if (width <= 0 || height <= 0) {
			return false;
		}
		const UINT sub = volume ? 0u : m->subresource(*tex, 0, slice);
		const D3D12_RESOURCE_DESC resourceDesc = tex->resource->GetDesc();
		D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
		UINT rows = 0;
		UINT64 rowBytes = 0;
		UINT64 total = 0;
		m->device->GetCopyableFootprints(&resourceDesc, sub, 1, 0, &footprint, &rows, &rowBytes, &total);
		footprint.Footprint.Depth = 1;
		total = static_cast<UINT64>(footprint.Footprint.RowPitch) * rows;

		// One-shot: a capture is a diagnostic path, not a per-frame one.
		ComPtr<ID3D12Resource> staging;
		const D3D12_HEAP_PROPERTIES props{ D3D12_HEAP_TYPE_READBACK };
		D3D12_RESOURCE_DESC bufferDesc{};
		bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		bufferDesc.Width = total;
		bufferDesc.Height = 1;
		bufferDesc.DepthOrArraySize = 1;
		bufferDesc.MipLevels = 1;
		bufferDesc.SampleDesc.Count = 1;
		bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		if (FAILED(m->device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &bufferDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
			IID_PPV_ARGS(&staging)))) {
			return false;
		}
		m->beginList();
		if (volume) {
			m->textureState(*tex, D3D12_RESOURCE_STATE_COPY_SOURCE, 0, 1);
		}
		else {
			m->textureState(*tex, D3D12_RESOURCE_STATE_COPY_SOURCE, 0, 1, slice, 1);
		}
		m->flushBarriers();
		D3D12_TEXTURE_COPY_LOCATION dst{};
		dst.pResource = staging.Get();
		dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		dst.PlacedFootprint = footprint;
		D3D12_TEXTURE_COPY_LOCATION src{};
		src.pResource = tex->resource.Get();
		src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		src.SubresourceIndex = sub;
		const D3D12_BOX box{ 0, 0, volume ? slice : 0u, desc.width, desc.height, volume ? slice + 1 : 1u };
		m->list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
		m->flush();

		void* mapped = nullptr;
		const D3D12_RANGE range{ 0, static_cast<SIZE_T>(total) };
		if (FAILED(staging->Map(0, &range, &mapped))) {
			return false;
		}
		// Rows as the texture holds them, texels by the one rule (texelToRgba8).
		const uint32_t texelBytes = (std::max)(1u, static_cast<uint32_t>(rowBytes / (std::max)(1u, desc.width)));
		rgba.resize(static_cast<size_t>(width) * static_cast<size_t>(height) * 4u);
		for (int y = 0; y < height; ++y) {
			const auto* row = static_cast<const uint8_t*>(mapped) + static_cast<size_t>(y) * footprint.Footprint.RowPitch;
			texelsToRgba8(desc.format, row, texelBytes, static_cast<size_t>(width), rgba.data() + static_cast<size_t>(y) * static_cast<size_t>(width) * 4u);
		}
		const D3D12_RANGE none{ 0, 0 };
		staging->Unmap(0, &none);
		return true;
	}
}
#endif
