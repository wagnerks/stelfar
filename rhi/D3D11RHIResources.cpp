#ifdef _WIN32
#include "rhi/D3D11RHIImpl.h"

#include <algorithm>
#include <cstring>

namespace SFE::Render {
	using d11::ComPtr;
	using D3DCommon::live;

	namespace {
		bool onlyUniform(const BufferUsage usage) {
			return (usage & BufferUsage::Uniform) && !(usage & (BufferUsage::Vertex | BufferUsage::Index | BufferUsage::Storage | BufferUsage::Indirect));
		}

		bool readable(const CpuAccess access) {
			return access == CpuAccess::Read || access == CpuAccess::ReadWrite;
		}

		uint64_t viewKey(const size_t offset, const size_t bytes) {
			return (static_cast<uint64_t>(offset) << 32) | static_cast<uint64_t>(bytes);
		}

		// Bytes a row of an image as given to the RHI, and as kept: blocks for a compressed format.
		size_t givenRowBytes(const d11::Texture& t, const uint32_t w) {
			if (isBlockCompressed(t.desc.format)) {
				return static_cast<size_t>((w + 3u) / 4u) * (t.desc.format == TextureFormat::BC4_UNORM ? 8u : 16u);
			}
			return static_cast<size_t>(w) * D3DCommon::givenTexelBytes(D3DCommon::formatInfo(t.desc.format));
		}
		size_t keptRowBytes(const d11::Texture& t, const uint32_t w) {
			if (isBlockCompressed(t.desc.format) && !t.grey) {
				return static_cast<size_t>((w + 3u) / 4u) * (t.desc.format == TextureFormat::BC4_UNORM ? 8u : 16u);
			}
			return static_cast<size_t>(w) * D3DCommon::keptTexelBytes(t.info);
		}
		uint32_t rowsOf(const d11::Texture& t, const uint32_t h) {
			return isBlockCompressed(t.desc.format) && !t.grey ? (h + 3u) / 4u : h;
		}

		// Texels as the RHI gives them made what the texture keeps: three channels four, a grey's red into each.
		const void* converted(const d11::Texture& t, const void* data, const uint32_t w, const uint32_t h, const uint32_t slices,
			std::vector<uint8_t>& scratch)
		{
			const auto given = D3DCommon::formatInfo(t.desc.format);
			if (!t.grey && given.givenChannels == given.keptChannels) {
				return data;
			}
			const size_t rowBytes = keptRowBytes(t, w);
			const size_t sliceBytes = rowBytes * rowsOf(t, h);
			const size_t givenSlice = t.grey ? static_cast<size_t>(imageBytes(t.desc.format, w, h)) : givenRowBytes(t, w) * h;
			scratch.resize(sliceBytes * slices);
			for (uint32_t s = 0; s < slices; ++s) {
				const auto* in = static_cast<const uint8_t*>(data) + givenSlice * s;
				uint8_t* out = scratch.data() + sliceBytes * s;
				if (t.grey) {
					D3DCommon::greyToRgba8(t.desc.format, in, out, w, h, rowBytes);
				}
				else {
					D3DCommon::copyTexels(t.info, t.desc.format, in, out, w, h, rowBytes);
				}
			}
			return scratch.data();
		}

		// A block of at least `bytes` zeros, shared by every thread that makes textures and never written: the levels and
		// layers a texture is made with nothing in. The last one asked is kept for the next (up to 32 MB), as most are
		// smaller than the first that needed it.
		std::shared_ptr<const std::vector<uint8_t>> zerosOf(const size_t bytes) {
			static std::mutex mutex;
			static std::shared_ptr<const std::vector<uint8_t>> kept;
			std::lock_guard lock(mutex);
			if (kept && kept->size() >= bytes) {
				return kept;
			}
			auto made = std::make_shared<const std::vector<uint8_t>>(bytes, uint8_t{ 0 });
			if (bytes <= (size_t{ 32 } << 20)) {
				kept = made;
			}
			return made;
		}
	}

	// ---- Buffers ----

	bool D3D11RHI::Impl::makeBuffer(const BufferDesc& desc, const void* data, d11::Buffer& out) {
		out.desc = desc;
		out.bytes = d11::roundUp((std::max)(desc.size, size_t{ 16 }), d11::kConstantAlign);
		std::vector<uint8_t> padded;
		const void* initial = data;
		if (data && out.bytes != desc.size) {
			padded.assign(out.bytes, 0);
			std::memcpy(padded.data(), data, desc.size);
			initial = padded.data();
		}

		D3D11_BUFFER_DESC bd{};
		bd.ByteWidth = static_cast<UINT>(out.bytes);
		bd.Usage = D3D11_USAGE_DEFAULT;
		if (onlyUniform(desc.usage)) {
			// What a map hands out and a partial write lands in: a constant buffer is written whole.
			out.shadow.assign(out.bytes, 0);
			if (data) {
				std::memcpy(out.shadow.data(), data, desc.size);
			}
			bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			const D3D11_SUBRESOURCE_DATA sub{ out.shadow.data(), 0, 0 };
			const HRESULT hr = device->CreateBuffer(&bd, &sub, &out.constants);
			checkHr(hr, "CreateBuffer (uniform)");
			return SUCCEEDED(hr);
		}
		// Every other buffer can be bound every way but as constants: a storage buffer a shader reads or writes, raw.
		bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		if (desc.usage & BufferUsage::Vertex) {
			bd.BindFlags |= D3D11_BIND_VERTEX_BUFFER;
		}
		if (desc.usage & BufferUsage::Index) {
			bd.BindFlags |= D3D11_BIND_INDEX_BUFFER;
		}
		bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
		if (desc.usage & BufferUsage::Indirect) {
			bd.MiscFlags |= D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
		}
		const D3D11_SUBRESOURCE_DATA sub{ initial, 0, 0 };
		const HRESULT hr = device->CreateBuffer(&bd, initial ? &sub : nullptr, &out.buffer);
		if (FAILED(hr)) {
			checkHr(hr, "CreateBuffer");
			return false;
		}
		return true;
	}

	void D3D11RHI::Impl::prepareBuffer(d11::Buffer& buffer, const bool zero) {
		if (zero && buffer.buffer) {
			// Zeros, as on every backend (RenderHardwareInterface::createBuffer); cleared by the GPU, a mesh pool being
			// hundreds of MB.
			const UINT zeros[4] = { 0, 0, 0, 0 };
			if (auto* uav = bufferUav(buffer, 0, buffer.bytes)) {
				ctx->ClearUnorderedAccessViewUint(uav, zeros);
			}
		}
		if (buffer.desc.usage & BufferUsage::Uniform) {
			constantsOf(buffer);
		}
	}

	// Made by the device on the calling thread with its contents; what it needs of the context (zeros where it was
	// given none, the twin a uniform binding reads) done by the device's thread before a list can name it.
	BufferHandle D3D11RHI::createBuffer(const BufferDesc& desc, const void* initialData) {
		if (!m->device || desc.size == 0) {
			return {};
		}
		d11::Buffer buffer;
		if (!m->makeBuffer(desc, initialData, buffer)) {
			return {};
		}
		const bool prepare = buffer.buffer && (!initialData || (desc.usage & BufferUsage::Uniform));
		trackBufferMemory(buffer.desc, true);
		BufferHandle handle;
		handle.id = m->buffers.store(std::move(buffer));
		if (handle && prepare) {
			m->onDevice([impl = m.get(), id = handle.id, zero = !initialData] {
				if (auto* made = impl->buffers.get(id)) {
					impl->prepareBuffer(*made, zero);
				}
			});
		}
		return handle;
	}

	void D3D11RHI::Impl::destroyBufferNow(const uint32_t id) {
		if (auto* buffer = live(buffers, id)) {
			rhi.trackBufferMemory(buffer->desc, false);
			buffers.recycle(id);
		}
	}

	void D3D11RHI::destroyBuffer(const BufferHandle handle) {
		m->onDevice([impl = m.get(), id = handle.id] {
			if (!impl->buffers.get(id)) {
				return;
			}
			if (impl->rec.listsOpen()) {
				if (std::find(impl->pendingBufferDestroys.begin(), impl->pendingBufferDestroys.end(), id) == impl->pendingBufferDestroys.end()) {
					impl->pendingBufferDestroys.push_back(id);
				}
				return;
			}
			impl->destroyBufferNow(id);
		});
	}

	ID3D11Buffer* D3D11RHI::Impl::constantsOf(d11::Buffer& buffer) {
		if (!buffer.buffer || buffer.transient) {
			return buffer.constants.Get();
		}
		if (!buffer.constants) {
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = static_cast<UINT>(buffer.bytes);
			bd.Usage = D3D11_USAGE_DEFAULT;
			bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			if (FAILED(device->CreateBuffer(&bd, nullptr, &buffer.constants))) {
				RhiLog::error("D3D11RHI: no constants for a buffer of %zu bytes bound as uniform", buffer.desc.size);
				return nullptr;
			}
			buffer.constantsStale = true;
		}
		if (buffer.constantsStale) {
			ctx->CopyResource(buffer.constants.Get(), buffer.buffer.Get());
			buffer.constantsStale = false;
		}
		return buffer.constants.Get();
	}

	ID3D11ShaderResourceView* D3D11RHI::Impl::bufferSrv(d11::Buffer& buffer, const size_t offset, size_t bytes) {
		if (!buffer.buffer || offset % 4 != 0 || offset >= buffer.bytes) {
			return nullptr;
		}
		bytes = (std::min)(d11::roundUp(bytes, 4), buffer.bytes - offset);
		auto& view = buffer.srvs[viewKey(offset, bytes)];
		if (!view) {
			D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
			desc.Format = DXGI_FORMAT_R32_TYPELESS;
			desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
			desc.BufferEx.FirstElement = static_cast<UINT>(offset / 4);
			desc.BufferEx.NumElements = static_cast<UINT>(bytes / 4);
			desc.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
			checkHr(device->CreateShaderResourceView(buffer.buffer.Get(), &desc, &view), "a buffer's view");
		}
		return view.Get();
	}

	ID3D11UnorderedAccessView* D3D11RHI::Impl::bufferUav(d11::Buffer& buffer, const size_t offset, size_t bytes) {
		if (!buffer.buffer || offset % 4 != 0 || offset >= buffer.bytes) {
			return nullptr;
		}
		bytes = (std::min)(d11::roundUp(bytes, 4), buffer.bytes - offset);
		auto& view = buffer.uavs[viewKey(offset, bytes)];
		if (!view) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC desc{};
			desc.Format = DXGI_FORMAT_R32_TYPELESS;
			desc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			desc.Buffer.FirstElement = static_cast<UINT>(offset / 4);
			desc.Buffer.NumElements = static_cast<UINT>(bytes / 4);
			desc.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
			checkHr(device->CreateUnorderedAccessView(buffer.buffer.Get(), &desc, &view), "a buffer's storage view");
		}
		return view.Get();
	}

	void D3D11RHI::Impl::writeBuffer(d11::Buffer& buffer, const size_t offset, const size_t size, const void* data) {
		if (!data || size == 0) {
			return;
		}
		if (offset + size > buffer.desc.size) {
			RhiLog::error("D3D11RHI: a write of %zu bytes at %zu past a buffer of %zu", size, offset, buffer.desc.size);
			return;
		}
		if (!buffer.buffer) {
			std::memcpy(buffer.shadow.data() + offset, data, size);
			ctx->UpdateSubresource(buffer.constants.Get(), 0, nullptr, buffer.shadow.data(), 0, 0);
			return;
		}
		const D3D11_BOX box{ static_cast<UINT>(offset), 0, 0, static_cast<UINT>(offset + size), 1, 1 };
		ctx->UpdateSubresource(buffer.buffer.Get(), 0, &box, data, 0, 0);
		buffer.constantsStale = buffer.constants != nullptr;
		buffer.stagingStale = true;
	}

	void D3D11RHI::Impl::gpuWrote(const uint32_t id) {
		auto* buffer = live(buffers, id);
		if (!buffer || !buffer->buffer) {
			return;
		}
		buffer->constantsStale = buffer->constants != nullptr && !buffer->transient;
		buffer->stagingStale = true;
		if (readable(buffer->desc.cpuAccess) && std::find(stageAfter.begin(), stageAfter.end(), id) == stageAfter.end()) {
			stageAfter.push_back(id);
		}
	}

	void D3D11RHI::updateBuffer(const BufferHandle handle, const size_t offset, const size_t size, const void* data) {
		if (!data || size == 0) {
			return;
		}
		if (!onDeviceThread()) {
			const auto* buffer = live(m->buffers, handle.id);
			if (!buffer) {
				return;
			}
			if (offset + size > buffer->desc.size) {
				RhiLog::error("D3D11RHI: a write of %zu bytes at %zu past a buffer of %zu", size, offset, buffer->desc.size);
				return;
			}
			if (buffer->buffer) {
				auto staging = m->stageBuffer(size, data);
				if (!staging) {
					return;
				}
				m->mailbox.post([impl = m.get(), id = handle.id, offset, size, staging = std::move(staging)] {
					if (auto* made = impl->buffers.get(id)) {
						impl->copyBufferFrom(*made, offset, size, staging.Get());
					}
				});
				return;
			}
			// A buffer that is only uniform keeps its bytes in the shadow a map hands out, which only the device's thread
			// writes: D3D11's one write still copied twice.
			const auto* bytes = static_cast<const uint8_t*>(data);
			m->mailbox.post([impl = m.get(), id = handle.id, offset, copy = std::vector<uint8_t>(bytes, bytes + size)] {
				if (auto* made = impl->buffers.get(id)) {
					impl->writeBuffer(*made, offset, copy.size(), copy.data());
				}
			});
			return;
		}
		m->mailbox.drain();
		if (auto* buffer = live(m->buffers, handle.id)) {
			m->writeBuffer(*buffer, offset, size, data);
		}
	}

	void* D3D11RHI::mapBuffer(const BufferHandle handle, const MapMode mode) {
		if (!onDeviceThread()) {
			RhiLog::error("D3D11RHI: a buffer mapped off the device's thread");
			return nullptr;
		}
		m->mailbox.drain();
		auto* buffer = live(m->buffers, handle.id);
		if (!buffer || buffer->transient) {
			return nullptr;
		}
		if (buffer->shadow.size() < buffer->bytes) {
			buffer->shadow.resize(buffer->bytes);
		}
		if (mode != MapMode::Write && buffer->buffer) {
			// What the GPU holds, through a copy: waits for the copy, which a buffer written by the GPU had queued at the
			// end of the list that wrote it.
			if (!buffer->staging) {
				D3D11_BUFFER_DESC bd{};
				bd.ByteWidth = static_cast<UINT>(buffer->bytes);
				bd.Usage = D3D11_USAGE_STAGING;
				bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
				if (FAILED(m->device->CreateBuffer(&bd, nullptr, &buffer->staging))) {
					return nullptr;
				}
				buffer->stagingStale = true;
			}
			if (buffer->stagingStale) {
				m->ctx->CopyResource(buffer->staging.Get(), buffer->buffer.Get());
				buffer->stagingStale = false;
			}
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (FAILED(m->ctx->Map(buffer->staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
				return nullptr;
			}
			std::memcpy(buffer->shadow.data(), mapped.pData, buffer->bytes);
			m->ctx->Unmap(buffer->staging.Get(), 0);
		}
		buffer->mapped = true;
		buffer->mapMode = mode;
		return buffer->shadow.data();
	}

	void D3D11RHI::unmapBuffer(const BufferHandle handle) {
		if (!onDeviceThread()) {
			RhiLog::error("D3D11RHI: a buffer unmapped off the device's thread");
			return;
		}
		auto* buffer = live(m->buffers, handle.id);
		if (!buffer || !buffer->mapped) {
			return;
		}
		buffer->mapped = false;
		if (buffer->mapMode == MapMode::Read) {
			return;
		}
		if (!buffer->buffer) {
			m->ctx->UpdateSubresource(buffer->constants.Get(), 0, nullptr, buffer->shadow.data(), 0, 0);
			return;
		}
		const D3D11_BOX box{ 0, 0, 0, static_cast<UINT>(buffer->desc.size), 1, 1 };
		m->ctx->UpdateSubresource(buffer->buffer.Get(), 0, &box, buffer->shadow.data(), 0, 0);
		buffer->constantsStale = buffer->constants != nullptr;
		buffer->stagingStale = true;
	}

	// ---- Transient memory ----

	BufferHandle D3D11RHI::Impl::makeTransientBuffer(const size_t size) {
		d11::Buffer buffer;
		buffer.transient = true;
		buffer.desc.size = size;
		buffer.desc.usage = BufferUsage::Uniform | BufferUsage::Storage | BufferUsage::Vertex | BufferUsage::Index;
		buffer.desc.cpuAccess = CpuAccess::Write;
		buffer.desc.debugName = "Transient";
		buffer.desc.always = "what a frame writes for itself goes through it";
		buffer.bytes = d11::roundUp((std::max)(size, size_t{ 16 }), d11::kConstantAlign);
		D3D11_BUFFER_DESC bd{};
		bd.ByteWidth = static_cast<UINT>(buffer.bytes);
		bd.Usage = D3D11_USAGE_DEFAULT;
		bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER;
		bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
		if (FAILED(device->CreateBuffer(&bd, nullptr, &buffer.buffer))) {
			return {};
		}
		bd.Usage = D3D11_USAGE_DYNAMIC;
		bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		bd.MiscFlags = 0;
		bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		if (FAILED(device->CreateBuffer(&bd, nullptr, &buffer.constants))) {
			return {};
		}
		rhi.trackBufferMemory(buffer.desc, true);
		BufferHandle handle;
		handle.id = buffers.store(std::move(buffer));
		return handle;
	}

	TransientAllocation D3D11RHI::allocTransient(const size_t size) {
		if (size == 0 || !m->device) {
			return {};
		}
		if (!live(m->buffers, m->transientBuffer.id)) {
			size_t capacity = size_t{ 1 } << 20;
			while (capacity < m->transientPeak) {
				capacity *= 2;
			}
			m->transientBuffer = m->makeTransientBuffer(capacity);
			m->transientData.assign(m->transientBuffer ? capacity : 0, 0);
			m->transientUsed = 0;
		}
		const size_t offset = d11::roundUp(m->transientUsed, d11::kConstantAlign);
		m->transientPeak = (std::max)(m->transientPeak, offset + size);
		if (offset + size > m->transientData.size()) {
			auto& overflow = m->transientOverflow.emplace_back();
			overflow.buffer = m->makeTransientBuffer(size);
			overflow.data.assign(d11::roundUp(size, d11::kConstantAlign), 0);
			return { overflow.buffer, 0, overflow.data.data() };
		}
		m->transientUsed = offset + size;
		return { m->transientBuffer, static_cast<uint32_t>(offset), m->transientData.data() + offset };
	}

	void D3D11RHI::Impl::uploadTransient() {
		const auto upload = [&](const BufferHandle handle, const uint8_t* data, const size_t used) {
			auto* buffer = live(buffers, handle.id);
			if (!buffer || used == 0) {
				return;
			}
			const size_t bytes = (std::min)(d11::roundUp(used, 16), buffer->bytes);
			const D3D11_BOX box{ 0, 0, 0, static_cast<UINT>(bytes), 1, 1 };
			ctx->UpdateSubresource(buffer->buffer.Get(), 0, &box, data, 0, 0);
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (SUCCEEDED(ctx->Map(buffer->constants.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
				std::memcpy(mapped.pData, data, bytes);
				ctx->Unmap(buffer->constants.Get(), 0);
			}
		};
		upload(transientBuffer, transientData.data(), transientUsed);
		for (const auto& overflow : transientOverflow) {
			upload(overflow.buffer, overflow.data.data(), overflow.data.size());
		}
	}

	void D3D11RHI::Impl::resetTransient() {
		transientUsed = 0;
		for (const auto& overflow : transientOverflow) {
			destroyBufferNow(overflow.buffer.id);
		}
		transientOverflow.clear();
		if (transientBuffer && transientPeak > transientData.size()) {
			// Too small for the list just replayed: the next allocation makes one sized to the peak.
			destroyBufferNow(transientBuffer.id);
			transientBuffer = {};
		}
	}

	// ---- Textures ----

	bool D3D11RHI::Impl::makeTexture(const TextureDesc& desc, const std::vector<const void*>& texels, const bool mipsFromLevel0,
		d11::Texture& out) const
	{
		out.desc = desc;
		out.grey = desc.swizzle == TextureSwizzle::Grey && (desc.format == TextureFormat::R8 || desc.format == TextureFormat::BC4_UNORM);
		out.info = D3DCommon::formatInfo(out.grey ? TextureFormat::RGBA8 : desc.format);
		if (!out.info.known) {
			RhiLog::warning("D3D11RHI: texture format %d has no DXGI one; made RGBA8", static_cast<int>(desc.format));
		}
		const uint32_t width = (std::max)(1u, desc.width);
		const uint32_t height = (std::max)(1u, desc.height);
		const bool volume = desc.dimension == TextureDimension::Tex3D;
		// The levels as made (createTexture's madeMipLevels), kept on the desc: what its memory is counted and let go of by.
		out.levels = (std::max)(1u, desc.mipLevels);
		out.desc.mipLevels = out.levels;
		out.layers = desc.dimension == TextureDimension::Cube ? 6u
			: desc.dimension == TextureDimension::Array ? (std::max)(1u, desc.depth) : 1u;

		UINT bind = D3D11_BIND_SHADER_RESOURCE;
		UINT misc = 0;
		if (desc.usage & TextureUsage::ColorAttachment) {
			bind |= D3D11_BIND_RENDER_TARGET;
		}
		if (desc.usage & TextureUsage::DepthStencilAttachment) {
			bind |= D3D11_BIND_DEPTH_STENCIL;
		}
		if (desc.usage & TextureUsage::Storage) {
			bind |= D3D11_BIND_UNORDERED_ACCESS;
		}
		if (mipsFromLevel0) {
			bind |= D3D11_BIND_RENDER_TARGET;
			misc |= D3D11_RESOURCE_MISC_GENERATE_MIPS;
		}
		if (desc.dimension == TextureDimension::Cube) {
			misc |= D3D11_RESOURCE_MISC_TEXTURECUBE;
		}

		// Every subresource given, as the texture keeps its texels; one given none, zeros.
		std::vector<D3D11_SUBRESOURCE_DATA> initial;
		std::vector<std::vector<uint8_t>> scratch;
		std::shared_ptr<const std::vector<uint8_t>> zeros;
		if (!texels.empty()) {
			if (texels.size() != size_t{ out.levels } * out.layers) {
				return false;
			}
			initial.resize(texels.size());
			scratch.resize(texels.size());
			const uint32_t slices = volume ? (std::max)(1u, desc.depth) : 1u;
			for (uint32_t layer = 0; layer < out.layers; ++layer) {
				for (uint32_t level = 0; level < out.levels; ++level) {
					const size_t at = level + size_t{ layer } * out.levels;
					const uint32_t w = (std::max)(1u, width >> level);
					const uint32_t h = (std::max)(1u, height >> level);
					const size_t row = keptRowBytes(out, w);
					const size_t slice = row * rowsOf(out, h);
					if (texels[at]) {
						initial[at].pSysMem = converted(out, texels[at], w, h, slices, scratch[at]);
					}
					else {
						if (!zeros || zeros->size() < slice * slices) {
							zeros = zerosOf(slice * slices);
						}
						initial[at].pSysMem = zeros->data();
					}
					initial[at].SysMemPitch = static_cast<UINT>(row);
					initial[at].SysMemSlicePitch = static_cast<UINT>(slice);
				}
			}
		}

		HRESULT hr = S_OK;
		if (volume) {
			D3D11_TEXTURE3D_DESC td{};
			td.Width = width;
			td.Height = height;
			td.Depth = (std::max)(1u, desc.depth);
			td.MipLevels = out.levels;
			td.Format = out.info.resource;
			td.Usage = D3D11_USAGE_DEFAULT;
			td.BindFlags = bind;
			td.MiscFlags = misc;
			ComPtr<ID3D11Texture3D> made;
			hr = device->CreateTexture3D(&td, initial.empty() ? nullptr : initial.data(), &made);
			out.resource = made;
		}
		else {
			D3D11_TEXTURE2D_DESC td{};
			td.Width = width;
			td.Height = height;
			td.MipLevels = out.levels;
			td.ArraySize = out.layers;
			td.Format = out.info.resource;
			td.SampleDesc.Count = (std::max)(1u, desc.sampleCount);
			td.Usage = D3D11_USAGE_DEFAULT;
			td.BindFlags = bind;
			td.MiscFlags = misc;
			ComPtr<ID3D11Texture2D> made;
			hr = device->CreateTexture2D(&td, initial.empty() ? nullptr : initial.data(), &made);
			out.resource = made;
		}
		if (FAILED(hr)) {
			RhiLog::error("D3D11RHI: a %ux%u texture of format %d could not be made (0x%08lX)", width, height, static_cast<int>(desc.format),
				static_cast<unsigned long>(hr));
			return false;
		}

		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = out.info.view;
		if (volume) {
			srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
			srv.Texture3D.MipLevels = out.levels;
		}
		else if (desc.dimension == TextureDimension::Cube) {
			srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
			srv.TextureCube.MipLevels = out.levels;
		}
		else if (desc.sampleCount > 1) {
			srv.ViewDimension = desc.dimension == TextureDimension::Array ? D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY : D3D11_SRV_DIMENSION_TEXTURE2DMS;
			srv.Texture2DMSArray.ArraySize = out.layers;
		}
		else if (desc.dimension == TextureDimension::Array) {
			srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
			srv.Texture2DArray.MipLevels = out.levels;
			srv.Texture2DArray.ArraySize = out.layers;
		}
		else {
			srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			srv.Texture2D.MipLevels = out.levels;
		}
		hr = device->CreateShaderResourceView(out.resource.Get(), &srv, &out.srv);
		if (FAILED(hr)) {
			RhiLog::error("D3D11RHI: a texture's view could not be made (0x%08lX)", static_cast<unsigned long>(hr));
			return false;
		}
		out.uavs.resize(out.levels);
		return true;
	}

	void D3D11RHI::Impl::uploadImage(d11::Texture& texture, const uint32_t level, const uint32_t layer, const uint32_t x, const uint32_t y,
		const uint32_t w, const uint32_t h, const uint32_t slices, const void* data)
	{
		std::vector<uint8_t> scratch;
		const void* texels = converted(texture, data, w, h, slices, scratch);
		const bool volume = texture.desc.dimension == TextureDimension::Tex3D;
		const UINT subresource = volume ? level : D3D11CalcSubresource(level, layer, texture.levels);
		// A compressed image's box covers whole blocks, past the level's edge where it ends in part of one.
		const uint32_t block = isBlockCompressed(texture.desc.format) && !texture.grey ? 4u : 1u;
		const D3D11_BOX box{ x, y, volume ? layer : 0u, static_cast<UINT>(d11::roundUp(x + w, block)), static_cast<UINT>(d11::roundUp(y + h, block)),
			volume ? layer + slices : 1u };
		const size_t row = keptRowBytes(texture, w);
		ctx->UpdateSubresource(texture.resource.Get(), subresource, &box, texels, static_cast<UINT>(row), static_cast<UINT>(row * rowsOf(texture, h)));
	}

	ComPtr<ID3D11Resource> D3D11RHI::Impl::stageImage(const d11::Texture& texture, const uint32_t w, const uint32_t h, const void* data) const {
		std::vector<uint8_t> scratch;
		const void* texels = converted(texture, data, w, h, 1, scratch);
		// Whole blocks for a compressed image, as the box uploadImage writes.
		const uint32_t block = isBlockCompressed(texture.desc.format) && !texture.grey ? 4u : 1u;
		const size_t row = keptRowBytes(texture, w);
		const D3D11_SUBRESOURCE_DATA sub{ texels, static_cast<UINT>(row), static_cast<UINT>(row * rowsOf(texture, h)) };
		HRESULT hr = S_OK;
		ComPtr<ID3D11Resource> out;
		if (texture.desc.dimension == TextureDimension::Tex3D) {
			D3D11_TEXTURE3D_DESC td{};
			td.Width = static_cast<UINT>(d11::roundUp(w, block));
			td.Height = static_cast<UINT>(d11::roundUp(h, block));
			td.Depth = 1;
			td.MipLevels = 1;
			td.Format = texture.info.resource;
			td.Usage = D3D11_USAGE_STAGING;
			td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			ComPtr<ID3D11Texture3D> made;
			hr = device->CreateTexture3D(&td, &sub, &made);
			out = made;
		}
		else {
			D3D11_TEXTURE2D_DESC td{};
			td.Width = static_cast<UINT>(d11::roundUp(w, block));
			td.Height = static_cast<UINT>(d11::roundUp(h, block));
			td.MipLevels = 1;
			td.ArraySize = 1;
			td.Format = texture.info.resource;
			td.SampleDesc.Count = 1;
			td.Usage = D3D11_USAGE_STAGING;
			td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			ComPtr<ID3D11Texture2D> made;
			hr = device->CreateTexture2D(&td, &sub, &made);
			out = made;
		}
		if (FAILED(hr)) {
			RhiLog::error("D3D11RHI: a %ux%u write's staging texture could not be made (0x%08lX)", w, h, static_cast<unsigned long>(hr));
			return nullptr;
		}
		return out;
	}

	void D3D11RHI::Impl::copyImageFrom(d11::Texture& texture, const uint32_t level, const uint32_t layer, const uint32_t x, const uint32_t y,
		ID3D11Resource* staging)
	{
		const bool volume = texture.desc.dimension == TextureDimension::Tex3D;
		const UINT subresource = volume ? level : D3D11CalcSubresource(level, layer, texture.levels);
		ctx->CopySubresourceRegion(texture.resource.Get(), subresource, x, y, volume ? layer : 0u, staging, 0, nullptr);
	}

	ComPtr<ID3D11Buffer> D3D11RHI::Impl::stageBuffer(const size_t size, const void* data) const {
		D3D11_BUFFER_DESC bd{};
		bd.ByteWidth = static_cast<UINT>(size);
		bd.Usage = D3D11_USAGE_STAGING;
		bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		const D3D11_SUBRESOURCE_DATA sub{ data, 0, 0 };
		ComPtr<ID3D11Buffer> out;
		if (FAILED(device->CreateBuffer(&bd, &sub, &out))) {
			RhiLog::error("D3D11RHI: a %zu-byte write's staging buffer could not be made", size);
			return nullptr;
		}
		return out;
	}

	void D3D11RHI::Impl::copyBufferFrom(d11::Buffer& buffer, const size_t offset, const size_t size, ID3D11Buffer* staging) {
		const D3D11_BOX box{ 0, 0, 0, static_cast<UINT>(size), 1, 1 };
		ctx->CopySubresourceRegion(buffer.buffer.Get(), 0, static_cast<UINT>(offset), 0, 0, staging, 0, &box);
		buffer.constantsStale = buffer.constants != nullptr;
		buffer.stagingStale = true;
	}

	void D3D11RHI::Impl::clearTexture(d11::Texture& texture) {
		// Zero, as the other backends make it: a pass reading it before anything is drawn there reads the same.
		const auto& desc = texture.desc;
		const bool volume = desc.dimension == TextureDimension::Tex3D;
		const bool ms = desc.sampleCount > 1;
		const float black[4] = { 0.f, 0.f, 0.f, 0.f };
		for (uint32_t level = 0; level < texture.levels; ++level) {
			if (texture.info.depth) {
				D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};
				dsv.Format = texture.info.depthView;
				if (ms) {
					dsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY;
					dsv.Texture2DMSArray.ArraySize = texture.layers;
				}
				else {
					dsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
					dsv.Texture2DArray.MipSlice = level;
					dsv.Texture2DArray.ArraySize = texture.layers;
				}
				ComPtr<ID3D11DepthStencilView> view;
				if (SUCCEEDED(device->CreateDepthStencilView(texture.resource.Get(), &dsv, &view))) {
					ctx->ClearDepthStencilView(view.Get(), D3D11_CLEAR_DEPTH | (texture.info.stencil ? D3D11_CLEAR_STENCIL : 0u), 0.f, 0);
				}
				continue;
			}
			if (desc.usage & TextureUsage::ColorAttachment) {
				D3D11_RENDER_TARGET_VIEW_DESC rtv{};
				rtv.Format = texture.info.view;
				if (volume) {
					rtv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE3D;
					rtv.Texture3D.MipSlice = level;
					rtv.Texture3D.WSize = UINT(-1);
				}
				else if (ms) {
					rtv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY;
					rtv.Texture2DMSArray.ArraySize = texture.layers;
				}
				else {
					rtv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
					rtv.Texture2DArray.MipSlice = level;
					rtv.Texture2DArray.ArraySize = texture.layers;
				}
				ComPtr<ID3D11RenderTargetView> view;
				if (SUCCEEDED(device->CreateRenderTargetView(texture.resource.Get(), &rtv, &view))) {
					ctx->ClearRenderTargetView(view.Get(), black);
				}
				continue;
			}
			if (auto* uav = textureUav(texture, level)) {
				const UINT zero[4] = { 0, 0, 0, 0 };
				ctx->ClearUnorderedAccessViewUint(uav, zero);
			}
		}
	}

	ID3D11UnorderedAccessView* D3D11RHI::Impl::textureUav(d11::Texture& texture, const uint32_t level) {
		if (!(texture.desc.usage & TextureUsage::Storage) || level >= texture.levels) {
			return nullptr;
		}
		auto& view = texture.uavs[level];
		if (!view) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC desc{};
			desc.Format = texture.info.view;
			if (texture.desc.dimension == TextureDimension::Tex3D) {
				desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D;
				desc.Texture3D.MipSlice = level;
				desc.Texture3D.WSize = UINT(-1);
			}
			else if (texture.layers > 1 || texture.desc.dimension == TextureDimension::Array) {
				desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
				desc.Texture2DArray.MipSlice = level;
				desc.Texture2DArray.ArraySize = texture.layers;
			}
			else {
				desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
				desc.Texture2D.MipSlice = level;
			}
			checkHr(device->CreateUnorderedAccessView(texture.resource.Get(), &desc, &view), "a texture's storage view");
		}
		return view.Get();
	}

	// Made by the device on the calling thread with its texels: what was given at the first level and zeros past it, or
	// zeros in every level and layer of a texture only sampled. What needs the context -- the levels past the first drawn
	// from it where the format lets the device (`mips`), a target or a storage texture zeroed (none can be made with
	// texels) -- done by the device's thread before a list can name it.
	TextureHandle D3D11RHI::createTexture(const TextureDesc& asked, const void* data) {
		if (!m->device) {
			return {};
		}
		TextureDesc desc = asked;
		desc.mipLevels = madeMipLevels(asked);
		// The texels every backend takes (takesTexelsAtCreation), the chain built from them where every one builds it.
		const bool given = takesTexelsAtCreation(desc, data);
		const uint32_t levels = desc.mipLevels;
		bool mips = given && levels > 1 && buildsMipChain(desc.format);
		if (mips) {
			// Made by the device where its format lets it; else the levels past the first stay zero.
			UINT support = 0;
			mips = SUCCEEDED(m->device->CheckFormatSupport(D3DCommon::formatInfo(desc.format).view, &support))
				&& (support & D3D11_FORMAT_SUPPORT_MIP_AUTOGEN) != 0;
		}
		const bool drawn = (desc.usage & (TextureUsage::ColorAttachment | TextureUsage::DepthStencilAttachment | TextureUsage::Storage));
		const uint32_t layers = desc.dimension == TextureDimension::Cube ? 6u
			: desc.dimension == TextureDimension::Array ? (std::max)(1u, desc.depth) : 1u;

		std::vector<const void*> texels; // null: zeros
		if (given || !drawn) {
			texels.assign(size_t{ levels } * layers, nullptr);
			if (given) {
				texels[0] = data;
			}
		}
		d11::Texture texture;
		if (!m->makeTexture(desc, texels, mips, texture)) {
			return {};
		}
		trackTextureMemory(texture.desc, true);
		TextureHandle handle;
		handle.id = m->textures.store(std::move(texture));
		if (handle && (mips || texels.empty())) {
			m->onDevice([impl = m.get(), id = handle.id, mips] {
				auto* made = impl->textures.get(id);
				if (!made) {
					return;
				}
				if (mips) {
					impl->ctx->GenerateMips(made->srv.Get());
				}
				else {
					impl->clearTexture(*made);
				}
			});
		}
		return handle;
	}

	// Made with its levels by the device on the calling thread, as createTexture makes any texture.
	TextureHandle D3D11RHI::createTextureLevels(const TextureDesc& desc, const std::vector<const void*>& levels) {
		const uint32_t levelCount = (std::max)(1u, desc.mipLevels);
		d11::Texture texture;
		if (!m->device || desc.dimension != TextureDimension::Tex2D || desc.sampleCount > 1 || levels.size() != levelCount
			|| std::find(levels.begin(), levels.end(), nullptr) != levels.end() || !m->makeTexture(desc, levels, false, texture)
			|| !texture.resource) {
			return RenderHardwareInterface::createTextureLevels(desc, levels);
		}
		trackTextureMemory(texture.desc, true);
		TextureHandle handle;
		handle.id = m->textures.store(std::move(texture));
		return handle;
	}

	void D3D11RHI::Impl::destroyTextureNow(const uint32_t id) {
		if (auto* texture = live(textures, id)) {
			rhi.trackTextureMemory(texture->desc, false);
			textures.recycle(id);
		}
	}

	void D3D11RHI::destroyTexture(const TextureHandle texture) {
		m->onDevice([impl = m.get(), id = texture.id] {
			if (!impl->textures.get(id)) {
				return;
			}
			if (impl->rec.listsOpen()) {
				if (std::find(impl->pendingTextureDestroys.begin(), impl->pendingTextureDestroys.end(), id) == impl->pendingTextureDestroys.end()) {
					impl->pendingTextureDestroys.push_back(id);
				}
				return;
			}
			impl->destroyTextureNow(id);
		});
	}

	// The resources and their views traded: a list binds by the handle, looked up as it is replayed (applyBinds).
	void D3D11RHI::exchangeTextures(const TextureHandle texture, const TextureHandle other) {
		m->onDevice([impl = m.get(), a = texture.id, b = other.id] {
			auto* x = impl->textures.get(a);
			auto* y = impl->textures.get(b);
			if (!x || !y || x == y) {
				return;
			}
			std::swap(x->resource, y->resource);
			std::swap(x->srv, y->srv);
			std::swap(x->uavs, y->uavs);
			std::swap(x->desc, y->desc);
			std::swap(x->info, y->info);
			std::swap(x->grey, y->grey);
			std::swap(x->levels, y->levels);
			std::swap(x->layers, y->layers);
		});
	}

	void D3D11RHI::updateTexture(const TextureHandle tex, const uint32_t x, const uint32_t y, const uint32_t w, const uint32_t h, TextureFormat,
		const void* data, const uint32_t mip, const uint32_t layer)
	{
		const auto* texture = live(m->textures, tex.id);
		if (!texture || !data || w == 0 || h == 0 || mip >= texture->levels) {
			return;
		}
		const uint32_t slices = texture->desc.dimension == TextureDimension::Tex3D ? (std::max)(1u, texture->desc.depth) : texture->layers;
		if (layer >= slices) {
			RhiLog::error("D3D11RHI: updateTexture of layer %u, the texture has %u", layer, slices);
			return;
		}
		if (!onDeviceThread()) {
			auto staging = m->stageImage(*texture, w, h, data);
			if (!staging) {
				return;
			}
			m->mailbox.post([=, impl = m.get(), staging = std::move(staging)] {
				if (auto* made = impl->textures.get(tex.id)) {
					impl->copyImageFrom(*made, mip, layer, x, y, staging.Get());
				}
			});
			return;
		}
		m->mailbox.drain();
		if (auto* made = live(m->textures, tex.id)) {
			m->uploadImage(*made, mip, layer, x, y, w, h, 1, data);
		}
	}

	void D3D11RHI::updateCubeFace(const TextureHandle tex, const uint32_t face, const uint32_t mip, const void* data) {
		const auto* texture = live(m->textures, tex.id);
		if (!texture || !data || face >= 6 || mip >= texture->levels || texture->desc.dimension != TextureDimension::Cube) {
			return;
		}
		const uint32_t w = (std::max)(1u, texture->desc.width >> mip);
		const uint32_t h = (std::max)(1u, texture->desc.height >> mip);
		if (!onDeviceThread()) {
			auto staging = m->stageImage(*texture, w, h, data);
			if (!staging) {
				return;
			}
			m->mailbox.post([=, impl = m.get(), staging = std::move(staging)] {
				if (auto* made = impl->textures.get(tex.id)) {
					impl->copyImageFrom(*made, mip, face, 0, 0, staging.Get());
				}
			});
			return;
		}
		m->mailbox.drain();
		if (auto* made = live(m->textures, tex.id)) {
			m->uploadImage(*made, mip, face, 0, 0, w, h, 1, data);
		}
	}

	uint64_t D3D11RHI::getNativeTextureId(const TextureHandle tex) const {
		const auto* texture = live(m->textures, tex.id);
		return texture ? reinterpret_cast<uint64_t>(texture->srv.Get()) : 0;
	}

	// ---- Samplers ----

	SamplerHandle D3D11RHI::createSampler(const SamplerDesc& desc) {
		if (!m->device) {
			return {};
		}
		const bool anisotropic = desc.maxAnisotropy > 1.f;
		const bool compare = desc.compareOp != CompareOp::None;
		D3D11_SAMPLER_DESC sd{};
		sd.Filter = static_cast<D3D11_FILTER>(D3DCommon::filter(desc, anisotropic));
		sd.AddressU = static_cast<D3D11_TEXTURE_ADDRESS_MODE>(D3DCommon::addressMode(desc.addressU));
		sd.AddressV = static_cast<D3D11_TEXTURE_ADDRESS_MODE>(D3DCommon::addressMode(desc.addressV));
		sd.AddressW = static_cast<D3D11_TEXTURE_ADDRESS_MODE>(D3DCommon::addressMode(desc.addressW));
		sd.MaxAnisotropy = anisotropic ? static_cast<UINT>((std::min)(desc.maxAnisotropy, 16.f)) : 1u;
		sd.ComparisonFunc = compare ? static_cast<D3D11_COMPARISON_FUNC>(D3DCommon::compareFunc(desc.compareOp)) : D3D11_COMPARISON_NEVER;
		D3DCommon::borderColor(desc.borderColor, sd.BorderColor);
		sd.MinLOD = 0.f;
		// Without mip filtering only the first level, as on the other backends.
		sd.MaxLOD = filterMips(desc.minFilter) ? D3D11_FLOAT32_MAX : 0.f;
		d11::Sampler sampler;
		sampler.desc = desc;
		if (FAILED(m->device->CreateSamplerState(&sd, &sampler.state))) {
			RhiLog::error("D3D11RHI: CreateSamplerState failed");
			return {};
		}
		SamplerHandle handle;
		handle.id = m->samplers.store(std::move(sampler));
		return handle;
	}

	void D3D11RHI::destroySampler(const SamplerHandle sampler) {
		m->onDevice([impl = m.get(), id = sampler.id] { impl->samplers.recycle(id); });
	}

	// ---- Framebuffers ----

	FramebufferHandle D3D11RHI::createFramebuffer(const FramebufferDesc& desc) {
		if (!m->device) {
			return {};
		}
		d11::Framebuffer fb;
		fb.desc = desc;
		for (const auto& attachment : desc.colorAttachments) {
			auto* texture = live(m->textures, attachment.texture.id);
			if (!texture || !(texture->desc.usage & TextureUsage::ColorAttachment)) {
				RhiLog::error("D3D11RHI: a framebuffer's colour attachment is not a colour target");
				return {};
			}
			const bool all = attachment.layer == UINT32_MAX;
			const bool volume = texture->desc.dimension == TextureDimension::Tex3D;
			const uint32_t slices = volume ? (std::max)(1u, texture->desc.depth >> attachment.mipLevel) : texture->layers;
			if (!all && attachment.layer >= slices) {
				RhiLog::error("D3D11RHI: a framebuffer's attachment at layer %u, the texture has %u", attachment.layer, slices);
				return {};
			}
			D3D11_RENDER_TARGET_VIEW_DESC rtv{};
			rtv.Format = texture->info.view;
			if (volume) {
				rtv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE3D;
				rtv.Texture3D.MipSlice = attachment.mipLevel;
				rtv.Texture3D.FirstWSlice = all ? 0u : attachment.layer;
				rtv.Texture3D.WSize = all ? UINT(-1) : 1u;
			}
			else if (texture->desc.sampleCount > 1) {
				rtv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY;
				rtv.Texture2DMSArray.FirstArraySlice = all ? 0u : attachment.layer;
				rtv.Texture2DMSArray.ArraySize = all ? texture->layers : 1u;
			}
			else {
				rtv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
				rtv.Texture2DArray.MipSlice = attachment.mipLevel;
				rtv.Texture2DArray.FirstArraySlice = all ? 0u : attachment.layer;
				rtv.Texture2DArray.ArraySize = all ? texture->layers : 1u;
			}
			ComPtr<ID3D11RenderTargetView> view;
			const HRESULT hr = m->device->CreateRenderTargetView(texture->resource.Get(), &rtv, &view);
			if (FAILED(hr)) {
				m->checkHr(hr, "CreateRenderTargetView");
				return {};
			}
			fb.rtvs.push_back(view);
		}
		if (desc.depthStencilAttachment) {
			const auto& attachment = *desc.depthStencilAttachment;
			auto* texture = live(m->textures, attachment.texture.id);
			if (!texture || !texture->info.depth) {
				RhiLog::error("D3D11RHI: a framebuffer's depth attachment is not a depth texture");
				return {};
			}
			const bool all = attachment.layer == UINT32_MAX;
			if (!all && attachment.layer >= texture->layers) {
				RhiLog::error("D3D11RHI: a framebuffer's depth at layer %u, the texture has %u", attachment.layer, texture->layers);
				return {};
			}
			D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};
			dsv.Format = texture->info.depthView;
			if (texture->desc.sampleCount > 1) {
				dsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY;
				dsv.Texture2DMSArray.FirstArraySlice = all ? 0u : attachment.layer;
				dsv.Texture2DMSArray.ArraySize = all ? texture->layers : 1u;
			}
			else {
				dsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
				dsv.Texture2DArray.MipSlice = attachment.mipLevel;
				dsv.Texture2DArray.FirstArraySlice = all ? 0u : attachment.layer;
				dsv.Texture2DArray.ArraySize = all ? texture->layers : 1u;
			}
			const HRESULT hr = m->device->CreateDepthStencilView(texture->resource.Get(), &dsv, &fb.dsv);
			if (FAILED(hr)) {
				m->checkHr(hr, "CreateDepthStencilView");
				return {};
			}
		}
		FramebufferHandle handle;
		handle.id = m->framebuffers.store(std::move(fb));
		return handle;
	}

	void D3D11RHI::destroyFramebuffer(const FramebufferHandle framebuffer) {
		m->onDevice([impl = m.get(), id = framebuffer.id] { impl->framebuffers.recycle(id); });
	}

	// ---- Passes and descriptor sets: as recorded ----

	RenderPassHandle D3D11RHI::createRenderPass(const RenderPassDesc& desc) {
		return m->rec.createRenderPass(desc);
	}

	void D3D11RHI::destroyRenderPass(const RenderPassHandle renderPass) {
		m->onDevice([impl = m.get(), renderPass] { impl->rec.destroyRenderPass(renderPass); });
	}

	DescriptorSetLayoutHandle D3D11RHI::createDescriptorSetLayout(const DescriptorSetLayoutDesc& desc) {
		return m->rec.createLayout(desc);
	}

	void D3D11RHI::destroyDescriptorSetLayout(const DescriptorSetLayoutHandle layout) {
		m->onDevice([impl = m.get(), layout] { impl->rec.destroyLayout(layout); });
	}

	DescriptorSetHandle D3D11RHI::allocateDescriptorSet(const DescriptorSetLayoutHandle layout) {
		return m->rec.allocateSet(layout);
	}

	void D3D11RHI::freeDescriptorSet(const DescriptorSetHandle set) {
		m->onDevice([impl = m.get(), set] { impl->rec.freeSet(set); });
	}

	void D3D11RHI::updateDescriptorSets(const std::vector<WriteDescriptor>& writes) {
		if (!onDeviceThread()) {
			m->mailbox.post([impl = m.get(), writes] { impl->rec.updateSets(writes); });
			return;
		}
		m->mailbox.drain();
		m->rec.updateSets(writes);
	}
}
#endif
