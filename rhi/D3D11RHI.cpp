#ifdef _WIN32
#include "rhi/D3D11RHIImpl.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <thread>

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3native.h>

#include "rhi/GraphicsLost.h"

namespace SFE::Render {
	using d11::ComPtr;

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
		// A pass's depth clear over part of the target: the value the constants hold, written where the triangle covers.
		constexpr const char* kClearDepthPs = R"(
cbuffer Clear : register(b0) { float4 value; };
float main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Depth { return value.x; }
)";
		// Indirect records, `maxDraws` of them from `argsOffset` a `stride` apart, copied 20 bytes apart; those past the
		// count (when `counted`) left with no instances. Each one's base vertex and instance into its own 256 bytes, the
		// constants an indirect draw of shader model 5 reads them from (SPIRV_Cross_VertexInfo).
		constexpr const char* kIndirectPrepCs = R"(
ByteAddressBuffer args : register(t0);
ByteAddressBuffer countBuffer : register(t1);
RWByteAddressBuffer outArgs : register(u0);
RWByteAddressBuffer outInfo : register(u1);
cbuffer Params : register(b0) { uint argsOffset; uint stride; uint countOffset; uint maxDraws; uint indexed; uint counted; uint pad0; uint pad1; };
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
	outArgs.Store4(i * 20, head);
	outArgs.Store(i * 20 + 16, last);
	const uint baseVertex = indexed != 0 ? head.w : head.z;
	const uint baseInstance = indexed != 0 ? last : head.w;
	outInfo.Store2(i * 256, uint2(baseVertex, baseInstance));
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

	D3D11RHI::D3D11RHI() : m(std::make_unique<Impl>(*this)) {}
	D3D11RHI::~D3D11RHI() = default;

	void D3D11RHI::Impl::checkHr(const HRESULT hr, const char* what) {
		if (SUCCEEDED(hr)) {
			return;
		}
		if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG) {
			if (!isGraphicsLost()) {
				const HRESULT reason = device ? device->GetDeviceRemovedReason() : hr;
				RhiLog::error("D3D11RHI: the device is lost at %s (0x%08lX, reason 0x%08lX)", what, static_cast<unsigned long>(hr),
					static_cast<unsigned long>(reason));
				graphicsLost();
			}
			return;
		}
		RhiLog::error("D3D11RHI: %s failed (0x%08lX)", what, static_cast<unsigned long>(hr));
	}

	bool D3D11RHI::Impl::createDevice() {
		const bool debug = envFlag("SFE_D3D_DEBUG");
		if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) {
			RhiLog::fatal("D3D11RHI: no DXGI factory");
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

		const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1 };
		const auto create = [&](const UINT flags, ComPtr<ID3D11Device>& outDevice, ComPtr<ID3D11DeviceContext>& outContext) {
			return D3D11CreateDevice(adapter.Get(), adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels,
				static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION, &outDevice, nullptr, &outContext);
		};
		ComPtr<ID3D11Device> base;
		ComPtr<ID3D11DeviceContext> baseContext;
		const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
		HRESULT hr = create(flags | (debug ? D3D11_CREATE_DEVICE_DEBUG : 0u), base, baseContext);
		if (FAILED(hr) && debug) {
			RhiLog::warning("D3D11RHI: no debug layer (Graphics Tools not installed); running without it");
			hr = create(flags, base, baseContext);
		}
		if (FAILED(hr) || FAILED(base.As(&device)) || FAILED(baseContext.As(&ctx))) {
			RhiLog::fatal("D3D11RHI: no Direct3D 11.1 device (0x%08lX)", static_cast<unsigned long>(hr));
			return false;
		}
		baseContext.As(&annotation);

		D3D11_FEATURE_DATA_D3D11_OPTIONS options{};
		device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &options, sizeof(options));
		if (!options.ConstantBufferOffsetting) {
			RhiLog::fatal("D3D11RHI: the device cannot bind a window of a constant buffer");
			return false;
		}

		if (adapter) {
			DXGI_ADAPTER_DESC1 desc{};
			adapter->GetDesc1(&desc);
			rhi.m_deviceName = narrow(desc.Description);
			rhi.m_deviceMemory = desc.DedicatedVideoMemory;
		}
		ComPtr<IDXGIFactory5> factory5;
		if (SUCCEEDED(factory.As(&factory5))) {
			BOOL allow = FALSE;
			if (SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof(allow)))) {
				tearing = allow == TRUE;
			}
		}

		if (debug && SUCCEEDED(device.As(&infoQueue))) {
			D3D11_MESSAGE_SEVERITY quiet[] = { D3D11_MESSAGE_SEVERITY_INFO, D3D11_MESSAGE_SEVERITY_MESSAGE };
			// A fragment shader writing an output no target is bound to, as a depth pre-pass's does: what OpenGL and
			// Vulkan drop without a word.
			D3D11_MESSAGE_ID ids[] = { D3D11_MESSAGE_ID_DEVICE_DRAW_RENDERTARGETVIEW_NOT_SET };
			D3D11_INFO_QUEUE_FILTER filter{};
			filter.DenyList.NumSeverities = static_cast<UINT>(std::size(quiet));
			filter.DenyList.pSeverityList = quiet;
			filter.DenyList.NumIDs = static_cast<UINT>(std::size(ids));
			filter.DenyList.pIDList = ids;
			infoQueue->AddStorageFilterEntries(&filter);
			infoQueue->SetMessageCountLimit(4096);
			// Told by drainMessages, never by stopping: with no debugger the layer's stop is an exception in the middle of
			// the call that raised it, which takes the program down there.
			for (const auto severity : { D3D11_MESSAGE_SEVERITY_CORRUPTION, D3D11_MESSAGE_SEVERITY_ERROR, D3D11_MESSAGE_SEVERITY_WARNING }) {
				infoQueue->SetBreakOnSeverity(severity, FALSE);
			}
		}
		RhiLog::info("D3D11RHI: %s%s", rhi.m_deviceName.c_str(), infoQueue ? " (debug layer)" : "");
		return true;
	}

	void D3D11RHI::Impl::drainMessages() {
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
			auto* message = reinterpret_cast<D3D11_MESSAGE*>(storage.data());
			if (FAILED(infoQueue->GetMessage(i, message, &length))) {
				continue;
			}
			const std::string text(message->pDescription, message->DescriptionByteLength > 0 ? message->DescriptionByteLength - 1 : 0);
			if (message->Severity == D3D11_MESSAGE_SEVERITY_CORRUPTION || message->Severity == D3D11_MESSAGE_SEVERITY_ERROR) {
				RhiLog::fatal("D3D validation: %s", text.c_str());
			}
			else {
				RhiLog::warning("D3D validation warning: %s", text.c_str());
			}
		}
		infoQueue->ClearStoredMessages();
	}

	bool D3D11RHI::Impl::createFixedObjects() {
		// What every frame stands on, each made or the start stopped at it: false at the first that could not be made.
		const auto made = [this](const HRESULT hr, const char* what) {
			checkHr(hr, what);
			if (FAILED(hr)) {
				RhiLog::fatal("D3D11RHI: %s could not be made (0x%08lX)", what, static_cast<unsigned long>(hr));
				return false;
			}
			return true;
		};
		const auto constantBuffer = [&](const UINT bytes, const bool dynamic, ComPtr<ID3D11Buffer>& out) {
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = static_cast<UINT>(d11::roundUp(bytes, 16));
			desc.Usage = dynamic ? D3D11_USAGE_DYNAMIC : D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			desc.CPUAccessFlags = dynamic ? D3D11_CPU_ACCESS_WRITE : 0;
			return made(device->CreateBuffer(&desc, nullptr, &out), "a constant buffer");
		};
		if (!constantBuffer(d11::kPushBytes, true, pushConstants) || !constantBuffer(16, true, vertexInfo)
			|| !constantBuffer(16, true, workgroups) || !constantBuffer(16, true, blitParams)
			|| !constantBuffer(32, true, indirectPrepParams) || !constantBuffer(1u << 20, false, constantScratch)) {
			return false;
		}

		std::string error;
		const auto shader = [&](const char* source, const ShaderStage stage, const char* name) {
			auto code = D3DShader::compile(source, stage, 50, name, cacheDir, error);
			if (code.empty()) {
				RhiLog::fatal("D3D11RHI: %s does not compile: %s", name, error.c_str());
			}
			return code;
		};
		const auto vs = shader(kBlitVs, ShaderStage::Vertex, "d3d11_blit.vs");
		const auto ps = shader(kBlitPs, ShaderStage::Fragment, "d3d11_blit.fs");
		const auto opaque = shader(kBlitOpaquePs, ShaderStage::Fragment, "d3d11_present.fs");
		const auto depth = shader(kBlitDepthPs, ShaderStage::Fragment, "d3d11_blit_depth.fs");
		const auto clearDepth = shader(kClearDepthPs, ShaderStage::Fragment, "d3d11_clear_depth.fs");
		const auto prep = shader(kIndirectPrepCs, ShaderStage::Compute, "d3d11_indirect.cs");
		if (vs.empty() || ps.empty() || opaque.empty() || depth.empty() || clearDepth.empty() || prep.empty()) {
			return false;
		}
		if (!made(device->CreateVertexShader(vs.data(), vs.size(), nullptr, &blitVs), "the blit's vertex shader")
			|| !made(device->CreatePixelShader(ps.data(), ps.size(), nullptr, &blitPs), "the blit's pixel shader")
			|| !made(device->CreatePixelShader(opaque.data(), opaque.size(), nullptr, &blitOpaquePs), "the present's pixel shader")
			|| !made(device->CreatePixelShader(depth.data(), depth.size(), nullptr, &blitDepthPs), "the depth blit's pixel shader")
			|| !made(device->CreatePixelShader(clearDepth.data(), clearDepth.size(), nullptr, &clearDepthPs), "the depth clear's pixel shader")
			|| !made(device->CreateComputeShader(prep.data(), prep.size(), nullptr, &indirectPrep), "the indirect records' copy")) {
			return false;
		}

		D3D11_SAMPLER_DESC sampler{};
		sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
		sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sampler.MaxLOD = D3D11_FLOAT32_MAX;
		sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
		if (!made(device->CreateSamplerState(&sampler, &pointSampler), "the point sampler")) {
			return false;
		}
		sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		if (!made(device->CreateSamplerState(&sampler, &linearSampler), "the linear sampler")) {
			return false;
		}

		D3D11_RASTERIZER_DESC raster{};
		raster.FillMode = D3D11_FILL_SOLID;
		raster.CullMode = D3D11_CULL_NONE;
		raster.DepthClipEnable = TRUE;
		if (!made(device->CreateRasterizerState(&raster, &blitRaster), "the blit's rasterizer state")) {
			return false;
		}

		D3D11_DEPTH_STENCIL_DESC depthDesc{};
		depthDesc.DepthEnable = FALSE;
		depthDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
		depthDesc.DepthFunc = D3D11_COMPARISON_ALWAYS;
		if (!made(device->CreateDepthStencilState(&depthDesc, &noDepth), "the no-depth state")) {
			return false;
		}
		depthDesc.DepthEnable = TRUE;
		depthDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
		if (!made(device->CreateDepthStencilState(&depthDesc, &depthWriteAlways), "the depth-write state")) {
			return false;
		}
		depthDesc.StencilEnable = TRUE;
		depthDesc.StencilReadMask = 0xFF;
		depthDesc.StencilWriteMask = 0xFF;
		depthDesc.FrontFace = { D3D11_STENCIL_OP_REPLACE, D3D11_STENCIL_OP_REPLACE, D3D11_STENCIL_OP_REPLACE, D3D11_COMPARISON_ALWAYS };
		depthDesc.BackFace = depthDesc.FrontFace;
		if (!made(device->CreateDepthStencilState(&depthDesc, &depthStencilWriteAlways), "the depth and stencil write state")) {
			return false;
		}

		D3D11_BLEND_DESC blend{};
		blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		return made(device->CreateBlendState(&blend, &noBlend), "the no-blend state");
	}

	bool D3D11RHI::init() {
		bindDeviceThread();
		if (m->device) {
			return true;
		}
		if (const RhiHost* h = host()) {
			m->cacheDir = h->shaderCacheDir();
		}
		if (!m->createDevice()) {
			return false;
		}
		const bool made = m->createFixedObjects();
		m->drainMessages();
		return made;
	}

	void D3D11RHI::Impl::waitGpu() {
		if (!device) {
			return;
		}
		D3D11_QUERY_DESC desc{ D3D11_QUERY_EVENT, 0 };
		ComPtr<ID3D11Query> query;
		if (FAILED(device->CreateQuery(&desc, &query))) {
			return;
		}
		ctx->End(query.Get());
		BOOL done = FALSE;
		while (ctx->GetData(query.Get(), &done, sizeof(done), 0) == S_FALSE && !isGraphicsLost()) {
			std::this_thread::yield();
		}
	}

	void D3D11RHI::waitIdle() {
		m->mailbox.drain();
		m->waitGpu();
	}

	void D3D11RHI::cleanup() {
		std::unique_ptr<Impl> old;
		{
			if (!m->device) {
				return;
			}
			m->mailbox.drain();
			m->waitGpu();
			m->drainMessages();
			m->ctx->ClearState();
			m->ctx->Flush();
			old = std::move(m);
			m = std::make_unique<Impl>(*this);
			m_presentSource = {};
		}
		old.reset();
	}

	bool D3D11RHI::Impl::ensureSwapchain(const RhiSurface& surface) {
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
			desc.BufferCount = 2;
			desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
			desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
			desc.Flags = flags;
			const HRESULT hr = factory->CreateSwapChainForHwnd(device.Get(), hwnd, &desc, nullptr, nullptr, &swapchain);
			if (FAILED(hr)) {
				checkHr(hr, "CreateSwapChainForHwnd");
				return false;
			}
			// The window's own keys: GLFW goes full screen, not DXGI.
			factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
			swapWidth = desc.Width;
			swapHeight = desc.Height;
		}
		else if (static_cast<UINT>(width) != swapWidth || static_cast<UINT>(height) != swapHeight) {
			backbufferRtv.Reset();
			ctx->OMSetRenderTargets(0, nullptr, nullptr);
			ctx->Flush();
			const HRESULT hr = swapchain->ResizeBuffers(0, static_cast<UINT>(width), static_cast<UINT>(height), DXGI_FORMAT_UNKNOWN, flags);
			if (FAILED(hr)) {
				checkHr(hr, "ResizeBuffers");
				return false;
			}
			swapWidth = static_cast<UINT>(width);
			swapHeight = static_cast<UINT>(height);
		}
		if (!backbufferRtv) {
			ComPtr<ID3D11Texture2D> buffer;
			if (FAILED(swapchain->GetBuffer(0, IID_PPV_ARGS(&buffer)))
				|| FAILED(device->CreateRenderTargetView(buffer.Get(), nullptr, &backbufferRtv))) {
				return false;
			}
		}
		return true;
	}

	void D3D11RHI::Impl::drawFullscreen(ID3D11ShaderResourceView* source, ID3D11PixelShader* ps, const bool flip, const bool linear,
		const uint32_t width, const uint32_t height)
	{
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (SUCCEEDED(ctx->Map(blitParams.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
			const float params[4] = { 1.f, flip ? -1.f : 1.f, 0.f, flip ? 1.f : 0.f };
			std::memcpy(mapped.pData, params, sizeof(params));
			ctx->Unmap(blitParams.Get(), 0);
		}
		ctx->IASetInputLayout(nullptr);
		ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx->VSSetShader(blitVs.Get(), nullptr, 0);
		ctx->PSSetShader(ps, nullptr, 0);
		ID3D11Buffer* params = blitParams.Get();
		ctx->VSSetConstantBuffers(0, 1, &params);
		ctx->PSSetShaderResources(0, 1, &source);
		ID3D11SamplerState* sampler = linear ? linearSampler.Get() : pointSampler.Get();
		ctx->PSSetSamplers(0, 1, &sampler);
		ctx->RSSetState(blitRaster.Get());
		const D3D11_VIEWPORT viewport{ 0.f, 0.f, static_cast<float>(width), static_cast<float>(height), 0.f, 1.f };
		ctx->RSSetViewports(1, &viewport);
		ctx->OMSetBlendState(noBlend.Get(), nullptr, 0xFFFFFFFFu);
		ctx->Draw(3, 0);
		ID3D11ShaderResourceView* none = nullptr;
		ctx->PSSetShaderResources(0, 1, &none);
		r.resources[1] = (std::max)(r.resources[1], 1u);
		// What the replay had set is set again by its next draw.
		r.stateDirty = true;
		r.vertexDirty = true;
		r.point[0].bindsDirty = true;
		r.point[0].pushDirty = true;
		r.baseVertex = INT_MIN;
	}

	void D3D11RHI::Impl::clearDepthArea(ID3D11DepthStencilView* dsv, const D3D11_RECT& area, const float depth, const uint8_t stencil,
		const bool withStencil)
	{
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (SUCCEEDED(ctx->Map(blitParams.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
			const float params[4] = { depth, 0.f, 0.f, 0.f };
			std::memcpy(mapped.pData, params, sizeof(params));
			ctx->Unmap(blitParams.Get(), 0);
		}
		std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> targets{};
		ID3D11DepthStencilView* bound = nullptr;
		ctx->OMGetRenderTargets(static_cast<UINT>(targets.size()), targets.data(), &bound);
		ctx->OMSetRenderTargets(0, nullptr, dsv);
		ctx->IASetInputLayout(nullptr);
		ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx->VSSetShader(blitVs.Get(), nullptr, 0);
		ctx->PSSetShader(clearDepthPs.Get(), nullptr, 0);
		ID3D11Buffer* params = blitParams.Get();
		ctx->VSSetConstantBuffers(0, 1, &params);
		ctx->PSSetConstantBuffers(0, 1, &params);
		ctx->RSSetState(blitRaster.Get());
		const D3D11_VIEWPORT viewport{ static_cast<float>(area.left), static_cast<float>(area.top), static_cast<float>(area.right - area.left),
			static_cast<float>(area.bottom - area.top), 0.f, 1.f };
		ctx->RSSetViewports(1, &viewport);
		ctx->OMSetDepthStencilState(withStencil ? depthStencilWriteAlways.Get() : depthWriteAlways.Get(), stencil);
		ctx->OMSetBlendState(noBlend.Get(), nullptr, 0xFFFFFFFFu);
		ctx->Draw(3, 0);
		ctx->OMSetRenderTargets(static_cast<UINT>(targets.size()), targets.data(), bound);
		for (auto* target : targets) {
			if (target) {
				target->Release();
			}
		}
		if (bound) {
			bound->Release();
		}
		// What the replay had set is set again by its next draw.
		r.stateDirty = true;
		r.vertexDirty = true;
		r.point[0].bindsDirty = true;
		r.point[0].pushDirty = true;
		r.baseVertex = INT_MIN;
	}

	void D3D11RHI::present() {
		if (!m->device) {
			return;
		}
		m->mailbox.drain();
		m->endFrameTiming();
		const RhiSurface surface = hostSurface();
		const bool show = surface.window && hostPresentsToScreen() && surface.visible;
		if (show && m->ensureSwapchain(surface)) {
			if (auto* source = D3DCommon::live(m->textures, m_presentSource.id); source && source->srv) {
				m->unbindResources(true, true);
				ID3D11RenderTargetView* rtv = m->backbufferRtv.Get();
				m->ctx->OMSetRenderTargets(1, &rtv, nullptr);
				m->ctx->OMSetDepthStencilState(m->noDepth.Get(), 0);
				const D3D11_RECT all{ 0, 0, static_cast<LONG>(m->swapWidth), static_cast<LONG>(m->swapHeight) };
				m->ctx->RSSetScissorRects(1, &all);
				m->drawFullscreen(source->srv.Get(), m->blitOpaquePs.Get(), true, true, m->swapWidth, m->swapHeight);
				m->ctx->OMSetRenderTargets(0, nullptr, nullptr);
			}
			const HRESULT hr = m->swapchain->Present(0, m->tearing ? DXGI_PRESENT_ALLOW_TEARING : 0u);
			m->checkHr(hr, "Present");
		}
		else {
			// Hidden, nothing presents, and nothing else held the CPU back: the frame kHiddenFrames back is waited for,
			// as a present would wait.
			auto& fence = m->hiddenFrames[m->hiddenFrame];
			if (fence) {
				BOOL done = FALSE;
				while (m->ctx->GetData(fence.Get(), &done, sizeof(done), 0) == S_FALSE && !isGraphicsLost()) {
					std::this_thread::yield();
				}
			}
			else {
				D3D11_QUERY_DESC desc{ D3D11_QUERY_EVENT, 0 };
				m->device->CreateQuery(&desc, &fence);
			}
			if (fence) {
				m->ctx->End(fence.Get());
			}
			m->ctx->Flush();
			m->hiddenFrame = (m->hiddenFrame + 1) % d11::kHiddenFrames;
		}
		m->frame = (m->frame + 1) % 2;
		m->drainMessages();
	}

	uint32_t D3D11RHI::frameInFlight() const {
		return m->frame;
	}

	void D3D11RHI::beginFrame() {
		m->mailbox.drain();
	}

	void D3D11RHI::setPresentBlitSource(const TextureHandle texture, SamplerHandle) {
		m_presentSource = texture;
	}

	void D3D11RHI::Impl::beginFrameTiming() {
		if (frameOpen || !device) {
			return;
		}
		auto& t = timing[timingSlot];
		if (!t.disjoint) {
			D3D11_QUERY_DESC disjoint{ D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
			D3D11_QUERY_DESC stamp{ D3D11_QUERY_TIMESTAMP, 0 };
			if (FAILED(device->CreateQuery(&disjoint, &t.disjoint)) || FAILED(device->CreateQuery(&stamp, &t.start))
				|| FAILED(device->CreateQuery(&stamp, &t.end))) {
				t.disjoint.Reset();
				return;
			}
		}
		ctx->Begin(t.disjoint.Get());
		ctx->End(t.start.Get());
		t.markCount = 0;
		frameOpen = true;
	}

	// Timestamp queries are in every Direct3D 11 device; a disjoint interval drops a frame, not the timing.
	bool D3D11RHI::timesGpu() const {
		return m && m->device;
	}

	void D3D11RHI::Impl::markGpu(const char* label, const bool endsPass) {
		beginFrameTiming();
		if (!frameOpen) {
			return;
		}
		auto& t = timing[timingSlot];
		if (t.markCount >= kMaxGpuMarks) {
			return;
		}
		if (t.marks.size() <= t.markCount) {
			D3D11_QUERY_DESC stamp{ D3D11_QUERY_TIMESTAMP, 0 };
			ComPtr<ID3D11Query> query;
			if (FAILED(device->CreateQuery(&stamp, &query))) {
				return;
			}
			t.marks.push_back(query);
			t.labels.resize(t.marks.size());
		}
		ctx->End(t.marks[t.markCount].Get());
		t.labels[t.markCount] = { label, endsPass };
		++t.markCount;
	}

	void D3D11RHI::Impl::endFrameTiming() {
		if (!frameOpen) {
			return;
		}
		auto& t = timing[timingSlot];
		ctx->End(t.end.Get());
		ctx->End(t.disjoint.Get());
		t.issued = true;
		frameOpen = false;
		timingSlot = (timingSlot + 1) % d11::kTimingFrames;

		// The oldest frame, which the GPU has had the frames since to finish: read if it has, never waited for.
		auto& old = timing[timingSlot];
		if (!old.issued) {
			return;
		}
		old.issued = false;
		D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint{};
		if (ctx->GetData(old.disjoint.Get(), &disjoint, sizeof(disjoint), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK || disjoint.Disjoint
			|| disjoint.Frequency == 0) {
			return;
		}
		UINT64 start = 0;
		UINT64 end = 0;
		if (ctx->GetData(old.start.Get(), &start, sizeof(start), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK
			|| ctx->GetData(old.end.Get(), &end, sizeof(end), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
			return;
		}
		const double perMs = static_cast<double>(disjoint.Frequency) / 1000.0;
		rhi.m_lastGpuMs = static_cast<double>(end - start) / perMs;
		if (old.markCount == 0) {
			return;
		}
		std::vector<double> atMs(old.markCount);
		UINT64 first = 0;
		for (uint32_t mark = 0; mark < old.markCount; ++mark) {
			UINT64 at = 0;
			if (ctx->GetData(old.marks[mark].Get(), &at, sizeof(at), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
				return;
			}
			first = mark == 0 ? at : first;
			atMs[mark] = static_cast<double>(at - first) / perMs;
		}
		rhi.publishGpuSpans(old.labels.data(), atMs.data(), old.markCount);
	}

	void D3D11RHI::writeGpuMark(const CommandListHandle cmd, const char* label, const bool endsPass) {
		m->rec.mark(cmd, label, endsPass);
	}

	bool D3D11RHI::readTexture(const TextureHandle handle, std::vector<uint8_t>& rgba, int& width, int& height, const uint32_t layer) {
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

		// One-shot: a capture is a diagnostic path, not a per-frame one.
		ComPtr<ID3D11Resource> staging;
		if (volume) {
			D3D11_TEXTURE3D_DESC stagingDesc{};
			stagingDesc.Width = desc.width;
			stagingDesc.Height = desc.height;
			stagingDesc.Depth = 1;
			stagingDesc.MipLevels = 1;
			stagingDesc.Format = tex->info.resource;
			stagingDesc.Usage = D3D11_USAGE_STAGING;
			stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			ComPtr<ID3D11Texture3D> made;
			if (FAILED(m->device->CreateTexture3D(&stagingDesc, nullptr, &made))) {
				return false;
			}
			staging = made;
			const D3D11_BOX box{ 0, 0, slice, desc.width, desc.height, slice + 1 };
			m->ctx->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, tex->resource.Get(), 0, &box);
		}
		else {
			D3D11_TEXTURE2D_DESC stagingDesc{};
			stagingDesc.Width = desc.width;
			stagingDesc.Height = desc.height;
			stagingDesc.MipLevels = 1;
			stagingDesc.ArraySize = 1;
			stagingDesc.Format = tex->info.resource;
			stagingDesc.SampleDesc.Count = 1;
			stagingDesc.Usage = D3D11_USAGE_STAGING;
			stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			ComPtr<ID3D11Texture2D> made;
			if (FAILED(m->device->CreateTexture2D(&stagingDesc, nullptr, &made))) {
				return false;
			}
			staging = made;
			m->ctx->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, tex->resource.Get(), D3D11CalcSubresource(0, slice, tex->levels), nullptr);
		}
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (FAILED(m->ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
			return false;
		}
		// Rows as the texture holds them, texels by the one rule (texelToRgba8).
		const uint32_t texelBytes = D3DCommon::keptTexelBytes(tex->info);
		rgba.resize(static_cast<size_t>(width) * static_cast<size_t>(height) * 4u);
		for (int y = 0; y < height; ++y) {
			const auto* row = static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch;
			uint8_t* out = rgba.data() + static_cast<size_t>(y) * static_cast<size_t>(width) * 4u;
			for (int x = 0; x < width; ++x) {
				texelToRgba8(desc.format, row + static_cast<size_t>(x) * texelBytes, out + static_cast<size_t>(x) * 4u);
			}
		}
		m->ctx->Unmap(staging.Get(), 0);
		return true;
	}
}
#endif
