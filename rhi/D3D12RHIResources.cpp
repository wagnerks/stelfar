#ifdef _WIN32
#include "rhi/D3D12RHIImpl.h"

#include <algorithm>
#include <cstring>

namespace SFE::Render {
	using d12::ComPtr;
	using D3DCommon::live;

	namespace {
		bool readable(const CpuAccess access) {
			return access == CpuAccess::Read || access == CpuAccess::ReadWrite;
		}

		D3D12_RESOURCE_DESC bufferDesc(const size_t bytes, const D3D12_RESOURCE_FLAGS flags) {
			D3D12_RESOURCE_DESC desc{};
			desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			desc.Width = bytes;
			desc.Height = 1;
			desc.DepthOrArraySize = 1;
			desc.MipLevels = 1;
			desc.SampleDesc.Count = 1;
			desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			desc.Flags = flags;
			return desc;
		}

		// Bytes a row of an image as given and as Direct3D keeps it: blocks for a compressed format.
		size_t keptRowBytes(const d12::Texture& t, const uint32_t w) {
			if (isBlockCompressed(t.desc.format)) {
				return static_cast<size_t>((w + 3u) / 4u) * (t.desc.format == TextureFormat::BC4_UNORM ? 8u : 16u);
			}
			return static_cast<size_t>(w) * D3DCommon::keptTexelBytes(t.info);
		}
		size_t givenRowBytes(const d12::Texture& t, const uint32_t w) {
			if (isBlockCompressed(t.desc.format)) {
				return keptRowBytes(t, w);
			}
			return static_cast<size_t>(w) * D3DCommon::givenTexelBytes(t.info);
		}
		uint32_t rowsOf(const d12::Texture& t, const uint32_t h) {
			return isBlockCompressed(t.desc.format) ? (h + 3u) / 4u : h;
		}
		// The format a copy into the texture names: a depth's plane, as it is sampled.
		DXGI_FORMAT copyFormat(const d12::Texture& t) {
			return t.info.depth ? t.info.view : t.info.resource;
		}
	}

	// ---- Descriptor pools, rings ----

	namespace D3D12Detail {
		void DescriptorPool::init(ID3D12Device* device, const D3D12_DESCRIPTOR_HEAP_TYPE type) {
			m_device = device;
			m_type = type;
			m_increment = device->GetDescriptorHandleIncrementSize(type);
		}

		D3D12_CPU_DESCRIPTOR_HANDLE DescriptorPool::alloc() {
			std::lock_guard lock(m_mutex);
			if (m_free.empty()) {
				constexpr UINT kChunk = 1024;
				D3D12_DESCRIPTOR_HEAP_DESC desc{};
				desc.Type = m_type;
				desc.NumDescriptors = kChunk;
				ComPtr<ID3D12DescriptorHeap> heap;
				if (!m_device || FAILED(m_device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap)))) {
					RhiLog::error("D3D12RHI: no more descriptors");
					return {};
				}
				const SIZE_T start = heap->GetCPUDescriptorHandleForHeapStart().ptr;
				for (UINT i = kChunk; i > 0; --i) {
					m_free.push_back(start + static_cast<SIZE_T>(i - 1) * m_increment);
				}
				m_heaps.push_back(std::move(heap));
			}
			const SIZE_T ptr = m_free.back();
			m_free.pop_back();
			return { ptr };
		}

		void DescriptorPool::free(const D3D12_CPU_DESCRIPTOR_HANDLE handle) {
			if (handle.ptr) {
				std::lock_guard lock(m_mutex);
				m_free.push_back(handle.ptr);
			}
		}

		void Ring::reset(const size_t capacity) {
			m_capacity = capacity;
			m_head = 0;
			m_used = 0;
			m_open = 0;
			m_spans.clear();
		}

		size_t Ring::alloc(const size_t size, const size_t align) {
			if (size == 0 || size > m_capacity) {
				return SIZE_MAX;
			}
			size_t pad = roundUp(m_head, align) - m_head;
			if (m_head + pad + size > m_capacity) {
				// Past the end: what is left there is spent, and the piece starts again at 0.
				const size_t waste = m_capacity - m_head;
				if (m_used + waste + size > m_capacity) {
					return SIZE_MAX;
				}
				m_used += waste;
				m_open += waste;
				m_head = 0;
				pad = 0;
			}
			if (m_used + pad + size > m_capacity) {
				return SIZE_MAX;
			}
			const size_t start = m_head + pad;
			m_head = start + size;
			if (m_head == m_capacity) {
				m_head = 0;
			}
			m_used += pad + size;
			m_open += pad + size;
			return start;
		}

		void Ring::close(const uint64_t fence) {
			if (m_open > 0) {
				m_spans.push_back({ m_open, fence });
				m_open = 0;
			}
		}

		void Ring::retire(const uint64_t completed) {
			while (!m_spans.empty() && m_spans.front().fence <= completed) {
				m_used -= m_spans.front().units;
				m_spans.pop_front();
			}
			if (m_used == 0) {
				m_head = 0;
			}
		}
	}

	// ---- Upload memory ----

	bool D3D12RHI::Impl::makeUpload(const size_t size, d12::UploadBuffer& out) const {
		const D3D12_HEAP_PROPERTIES props{ D3D12_HEAP_TYPE_UPLOAD };
		const auto desc = bufferDesc(d12::roundUp((std::max)(size, size_t{ 16 }), d12::kConstantAlign), D3D12_RESOURCE_FLAG_NONE);
		if (FAILED(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
			IID_PPV_ARGS(&out.resource)))) {
			RhiLog::error("D3D12RHI: no upload buffer of %zu bytes", size);
			return false;
		}
		void* mapped = nullptr;
		const D3D12_RANGE none{ 0, 0 };
		if (FAILED(out.resource->Map(0, &none, &mapped))) {
			out.resource.Reset();
			return false;
		}
		out.data = static_cast<uint8_t*>(mapped);
		out.address = out.resource->GetGPUVirtualAddress();
		out.capacity = static_cast<size_t>(desc.Width);
		return true;
	}

	d12::Staged D3D12RHI::Impl::stage(const size_t size, const size_t align, const bool inReplay) {
		const auto dedicated = [&]() -> d12::Staged {
			d12::UploadBuffer own;
			if (!makeUpload(size, own)) {
				return {};
			}
			d12::Staged staged{ own.resource.Get(), 0, own.data, own.address };
			retireWithNext.push_back(own.resource);
			return staged;
		};
		if (size > d12::kDedicatedUpload || size > uploadRing.capacity() / 2) {
			return dedicated();
		}
		size_t at = uploadRing.alloc(size, align);
		if (at == SIZE_MAX) {
			collect();
			at = uploadRing.alloc(size, align);
		}
		while (at == SIZE_MAX && uploadRing.inFlight()) {
			waitFence(uploadRing.oldestFence());
			collect();
			at = uploadRing.alloc(size, align);
		}
		if (at == SIZE_MAX && !inReplay && uploadRing.openUnits() > 0) {
			// The list being recorded holds the ring: run and waited for.
			flush();
			at = uploadRing.alloc(size, align);
		}
		if (at == SIZE_MAX) {
			return dedicated();
		}
		return { upload.resource.Get(), at, upload.data + at, upload.address + at };
	}

	// ---- Buffers ----

	bool D3D12RHI::Impl::makeBuffer(const BufferDesc& desc, d12::Buffer& out) {
		out.desc = desc;
		out.bytes = d12::roundUp((std::max)(desc.size, size_t{ 16 }), d12::kConstantAlign);
		// Committed memory starts as zeros, as every backend's buffers do (RenderHardwareInterface::createBuffer).
		const D3D12_HEAP_PROPERTIES props{ D3D12_HEAP_TYPE_DEFAULT };
		const auto rd = bufferDesc(out.bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		const HRESULT hr = device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr,
			IID_PPV_ARGS(&out.resource));
		if (FAILED(hr)) {
			checkHr(hr, "CreateCommittedResource (buffer)");
			return false;
		}
		out.address = out.resource->GetGPUVirtualAddress();
		out.state = D3D12_RESOURCE_STATE_COMMON;
		return true;
	}

	// Made by the device on the calling thread. Its contents, when given: written through the upload ring by the device's
	// thread, or from an upload buffer of their own filled on another, copied by the device's thread before a list can
	// name it.
	BufferHandle D3D12RHI::createBuffer(const BufferDesc& desc, const void* initialData) {
		if (!m->device || desc.size == 0) {
			return {};
		}
		d12::Buffer buffer;
		if (!m->makeBuffer(desc, buffer)) {
			return {};
		}
		d12::UploadBuffer upload;
		if (initialData && !onDeviceThread()) {
			if (!m->makeUpload(desc.size, upload)) {
				return {};
			}
			std::memcpy(upload.data, initialData, desc.size);
			upload.resource->Unmap(0, nullptr);
		}
		trackBufferMemory(buffer.desc, true);
		BufferHandle handle;
		handle.id = m->buffers.store(std::move(buffer));
		if (!handle || !initialData) {
			return handle;
		}
		if (onDeviceThread()) {
			m->mailbox.drain();
			if (auto* made = live(m->buffers, handle.id)) {
				m->writeBuffer(*made, 0, desc.size, initialData);
			}
			return handle;
		}
		m->mailbox.post([impl = m.get(), id = handle.id, source = upload.resource, size = desc.size] {
			auto* made = impl->buffers.get(id);
			if (!made) {
				return;
			}
			impl->beginList();
			impl->bufferState(*made, D3D12_RESOURCE_STATE_COPY_DEST);
			impl->flushBarriers();
			impl->list->CopyBufferRegion(made->resource.Get(), 0, source.Get(), 0, size);
			made->readbackStale = true;
			impl->retireWithNext.push_back(source);
		});
		return handle;
	}

	void D3D12RHI::Impl::destroyBufferNow(const uint32_t id) {
		if (auto* buffer = live(buffers, id)) {
			rhi.trackBufferMemory(buffer->desc, false, !buffer->upload);
			if (buffer->readback && buffer->readbackData) {
				buffer->readback->Unmap(0, nullptr);
			}
			retire(buffer->resource);
			retire(buffer->readback);
			buffers.recycle(id);
		}
	}

	void D3D12RHI::destroyBuffer(const BufferHandle handle) {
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

	void D3D12RHI::Impl::writeBufferSrv(const D3D12_CPU_DESCRIPTOR_HANDLE at, const d12::Buffer& buffer, const size_t offset, size_t bytes) const {
		if (!buffer.resource || offset % 4 != 0 || offset >= buffer.bytes) {
			device->CopyDescriptorsSimple(1, at, nullBuffer, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			return;
		}
		bytes = (std::min)(d12::roundUp((std::max)(bytes, size_t{ 4 }), 4), buffer.bytes - offset);
		D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
		desc.Format = DXGI_FORMAT_R32_TYPELESS;
		desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		desc.Buffer.FirstElement = offset / 4;
		desc.Buffer.NumElements = static_cast<UINT>(bytes / 4);
		desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
		device->CreateShaderResourceView(buffer.resource.Get(), &desc, at);
	}

	void D3D12RHI::Impl::writeBufferUav(const D3D12_CPU_DESCRIPTOR_HANDLE at, const d12::Buffer& buffer, const size_t offset, size_t bytes) const {
		if (!buffer.resource || buffer.upload || offset % 4 != 0 || offset >= buffer.bytes) {
			device->CopyDescriptorsSimple(1, at, nullBufferUav, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			return;
		}
		bytes = (std::min)(d12::roundUp((std::max)(bytes, size_t{ 4 }), 4), buffer.bytes - offset);
		D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
		desc.Format = DXGI_FORMAT_R32_TYPELESS;
		desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		desc.Buffer.FirstElement = offset / 4;
		desc.Buffer.NumElements = static_cast<UINT>(bytes / 4);
		desc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
		device->CreateUnorderedAccessView(buffer.resource.Get(), nullptr, &desc, at);
	}

	void D3D12RHI::Impl::writeBuffer(d12::Buffer& buffer, const size_t offset, const size_t size, const void* data) {
		if (!data || size == 0) {
			return;
		}
		if (offset + size > buffer.desc.size) {
			RhiLog::error("D3D12RHI: a write of %zu bytes at %zu past a buffer of %zu", size, offset, buffer.desc.size);
			return;
		}
		if (buffer.upload) {
			std::memcpy(buffer.upload + offset, data, size);
			return;
		}
		const auto staged = stage(size, 16, false);
		if (!staged) {
			return;
		}
		std::memcpy(staged.data, data, size);
		beginList();
		bufferState(buffer, D3D12_RESOURCE_STATE_COPY_DEST);
		flushBarriers();
		list->CopyBufferRegion(buffer.resource.Get(), offset, staged.resource, staged.offset, size);
		buffer.readbackStale = true;
	}

	void D3D12RHI::Impl::gpuWrote(const uint32_t id) {
		auto* buffer = live(buffers, id);
		if (!buffer || buffer->upload) {
			return;
		}
		buffer->readbackStale = true;
		if (readable(buffer->desc.cpuAccess) && std::find(stageAfter.begin(), stageAfter.end(), id) == stageAfter.end()) {
			stageAfter.push_back(id);
		}
	}

	bool D3D12RHI::Impl::ensureReadback(d12::Buffer& buffer) {
		if (buffer.readback) {
			return true;
		}
		const D3D12_HEAP_PROPERTIES props{ D3D12_HEAP_TYPE_READBACK };
		const auto rd = bufferDesc(buffer.bytes, D3D12_RESOURCE_FLAG_NONE);
		void* mapped = nullptr;
		if (FAILED(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
			IID_PPV_ARGS(&buffer.readback))) || FAILED(buffer.readback->Map(0, nullptr, &mapped))) {
			buffer.readback.Reset();
			return false;
		}
		buffer.readbackData = static_cast<uint8_t*>(mapped);
		buffer.readbackStale = true;
		return true;
	}

	void D3D12RHI::updateBuffer(const BufferHandle handle, const size_t offset, const size_t size, const void* data) {
		if (!data || size == 0) {
			return;
		}
		if (!onDeviceThread()) {
			const auto* buffer = live(m->buffers, handle.id);
			if (!buffer) {
				return;
			}
			if (offset + size > buffer->desc.size) {
				RhiLog::error("D3D12RHI: a write of %zu bytes at %zu past a buffer of %zu", size, offset, buffer->desc.size);
				return;
			}
			// Upload memory is written here from any thread, as it is by its owner on one (Vulkan's mapped buffers alike).
			if (buffer->upload) {
				std::memcpy(buffer->upload + offset, data, size);
				return;
			}
			if (const auto slice = m->stageOffThread(size, 16)) {
				std::memcpy(slice.data, data, size);
				m->mailbox.post([impl = m.get(), id = handle.id, offset, slice] { impl->copyBufferFrom(id, offset, slice); });
			}
			return;
		}
		m->mailbox.drain();
		if (auto* buffer = live(m->buffers, handle.id)) {
			m->writeBuffer(*buffer, offset, size, data);
		}
	}

	void* D3D12RHI::mapBuffer(const BufferHandle handle, const MapMode mode) {
		if (!onDeviceThread()) {
			RhiLog::error("D3D12RHI: a buffer mapped off the device's thread");
			return nullptr;
		}
		m->mailbox.drain();
		auto* buffer = live(m->buffers, handle.id);
		if (!buffer || buffer->upload) {
			return nullptr;
		}
		if (buffer->shadow.size() < buffer->bytes) {
			buffer->shadow.resize(buffer->bytes);
		}
		if (mode != MapMode::Write) {
			// What the GPU holds, through a copy: the one queued at the end of the list that wrote it, or one made now.
			if (!m->ensureReadback(*buffer)) {
				return nullptr;
			}
			if (buffer->readbackStale) {
				m->beginList();
				m->bufferState(*buffer, D3D12_RESOURCE_STATE_COPY_SOURCE);
				m->flushBarriers();
				m->list->CopyBufferRegion(buffer->readback.Get(), 0, buffer->resource.Get(), 0, buffer->bytes);
				buffer->readbackStale = false;
				buffer->readbackFence = m->fenceValue + 1;
			}
			if (buffer->readbackFence > m->fenceValue) {
				m->flush();
			}
			else {
				m->waitFence(buffer->readbackFence);
			}
			std::memcpy(buffer->shadow.data(), buffer->readbackData, buffer->bytes);
		}
		buffer->mapped = true;
		buffer->mapMode = mode;
		return buffer->shadow.data();
	}

	void D3D12RHI::unmapBuffer(const BufferHandle handle) {
		if (!onDeviceThread()) {
			RhiLog::error("D3D12RHI: a buffer unmapped off the device's thread");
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
		m->writeBuffer(*buffer, 0, buffer->desc.size, buffer->shadow.data());
	}

	// ---- Transient memory ----

	BufferHandle D3D12RHI::Impl::makeTransientBuffer(const size_t size) {
		d12::UploadBuffer memory;
		if (!makeUpload(size, memory)) {
			return {};
		}
		d12::Buffer buffer;
		buffer.desc.size = size;
		buffer.desc.usage = BufferUsage::Uniform | BufferUsage::Storage | BufferUsage::Vertex | BufferUsage::Index;
		buffer.desc.cpuAccess = CpuAccess::Write;
		buffer.desc.debugName = "Transient";
		buffer.desc.always = "what a frame writes for itself goes through it";
		buffer.resource = memory.resource;
		buffer.address = memory.address;
		buffer.upload = memory.data;
		buffer.bytes = memory.capacity;
		buffer.state = D3D12_RESOURCE_STATE_GENERIC_READ;
		rhi.trackBufferMemory(buffer.desc, true, false); // upload memory: the computer's own
		BufferHandle handle;
		handle.id = buffers.store(std::move(buffer));
		return handle;
	}

	TransientAllocation D3D12RHI::allocTransient(const size_t size) {
		if (size == 0 || !m->device) {
			return {};
		}
		if (!live(m->buffers, m->transientBuffer.id)) {
			// Room for a few frames of the most one took, as they are read while the next ones are written.
			size_t capacity = size_t{ 4 } << 20;
			while (capacity < m->transientPeak * 4) {
				capacity *= 2;
			}
			m->transientBuffer = m->makeTransientBuffer(capacity);
			m->transientRing.reset(m->transientBuffer ? capacity : 0);
		}
		const size_t bytes = d12::roundUp(size, d12::kConstantAlign);
		m->transientFrame += bytes;
		size_t offset = m->transientRing.alloc(bytes, d12::kConstantAlign);
		if (offset == SIZE_MAX) {
			m->collect();
			offset = m->transientRing.alloc(bytes, d12::kConstantAlign);
		}
		if (offset == SIZE_MAX) {
			// More than the frames in flight leave: a buffer of its own, let go at the present.
			const auto overflow = m->makeTransientBuffer(size);
			auto* buffer = live(m->buffers, overflow.id);
			if (!buffer) {
				return {};
			}
			m->transientOverflow.push_back(overflow);
			return { overflow, 0, buffer->upload };
		}
		auto* buffer = live(m->buffers, m->transientBuffer.id);
		return { m->transientBuffer, static_cast<uint32_t>(offset), buffer->upload + offset };
	}

	// ---- Textures ----

	bool D3D12RHI::Impl::makeTexture(const TextureDesc& desc, const bool renderable, d12::Texture& out) const {
		out.desc = desc;
		out.grey = desc.swizzle == TextureSwizzle::Grey && (desc.format == TextureFormat::R8 || desc.format == TextureFormat::BC4_UNORM);
		out.info = D3DCommon::formatInfo(desc.format);
		if (!out.info.known) {
			RhiLog::warning("D3D12RHI: texture format %d has no DXGI one; made RGBA8", static_cast<int>(desc.format));
		}
		const uint32_t width = (std::max)(1u, desc.width);
		const uint32_t height = (std::max)(1u, desc.height);
		const bool volume = desc.dimension == TextureDimension::Tex3D;
		// The levels as made (createTexture's madeMipLevels), kept on the desc: what its memory is counted and let go of by.
		out.levels = (std::max)(1u, desc.mipLevels);
		out.desc.mipLevels = out.levels;
		out.layers = desc.dimension == TextureDimension::Cube ? 6u
			: desc.dimension == TextureDimension::Array ? (std::max)(1u, desc.depth) : 1u;
		out.planes = out.info.stencil ? 2u : 1u;
		out.renderable = renderable || (desc.usage & TextureUsage::ColorAttachment);

		D3D12_RESOURCE_DESC rd{};
		rd.Dimension = volume ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		rd.Width = width;
		rd.Height = height;
		rd.DepthOrArraySize = static_cast<UINT16>(volume ? (std::max)(1u, desc.depth) : out.layers);
		rd.MipLevels = static_cast<UINT16>(out.levels);
		rd.Format = out.info.resource;
		rd.SampleDesc.Count = (std::max)(1u, desc.sampleCount);
		rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
		if (out.renderable && !out.info.depth) {
			rd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		}
		if (desc.usage & TextureUsage::DepthStencilAttachment) {
			rd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
		}
		if ((desc.usage & TextureUsage::Storage) && desc.sampleCount <= 1) {
			rd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		}
		const D3D12_HEAP_PROPERTIES props{ D3D12_HEAP_TYPE_DEFAULT };
		const HRESULT hr = device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr,
			IID_PPV_ARGS(&out.resource));
		if (FAILED(hr)) {
			RhiLog::error("D3D12RHI: a %ux%u texture of format %d could not be made (0x%08lX)", width, height, static_cast<int>(desc.format),
				static_cast<unsigned long>(hr));
			return false;
		}
		out.states.assign(static_cast<size_t>(out.levels) * out.layers * out.planes, D3D12_RESOURCE_STATE_COMMON);
		return true;
	}

	bool D3D12RHI::Impl::makeTextureViews(d12::Texture& texture) {
		const auto& desc = texture.desc;
		D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = texture.info.view;
		srv.Shader4ComponentMapping = texture.grey
			? D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0, 0, 0, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1)
			: D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		if (desc.dimension == TextureDimension::Tex3D) {
			srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
			srv.Texture3D.MipLevels = texture.levels;
		}
		else if (desc.dimension == TextureDimension::Cube) {
			srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
			srv.TextureCube.MipLevels = texture.levels;
		}
		else if (desc.sampleCount > 1) {
			if (desc.dimension == TextureDimension::Array) {
				srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
				srv.Texture2DMSArray.ArraySize = texture.layers;
			}
			else {
				srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
			}
		}
		else if (desc.dimension == TextureDimension::Array) {
			srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
			srv.Texture2DArray.MipLevels = texture.levels;
			srv.Texture2DArray.ArraySize = texture.layers;
		}
		else {
			srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			srv.Texture2D.MipLevels = texture.levels;
		}
		texture.srv = cpuViews.alloc();
		if (!texture.srv.ptr) {
			return false;
		}
		device->CreateShaderResourceView(texture.resource.Get(), &srv, texture.srv);
		texture.uavs.assign(texture.levels, D3D12_CPU_DESCRIPTOR_HANDLE{});
		return true;
	}

	D3D12_CPU_DESCRIPTOR_HANDLE D3D12RHI::Impl::textureUav(d12::Texture& texture, const uint32_t level) {
		if (!(texture.desc.usage & TextureUsage::Storage) || texture.desc.sampleCount > 1 || level >= texture.levels) {
			return {};
		}
		auto& view = texture.uavs[level];
		if (!view.ptr) {
			D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
			desc.Format = texture.info.view;
			if (texture.desc.dimension == TextureDimension::Tex3D) {
				desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
				desc.Texture3D.MipSlice = level;
				desc.Texture3D.WSize = UINT(-1);
			}
			else if (texture.layers > 1 || texture.desc.dimension == TextureDimension::Array) {
				desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
				desc.Texture2DArray.MipSlice = level;
				desc.Texture2DArray.ArraySize = texture.layers;
			}
			else {
				desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
				desc.Texture2D.MipSlice = level;
			}
			view = cpuViews.alloc();
			device->CreateUnorderedAccessView(texture.resource.Get(), nullptr, &desc, view);
		}
		return view;
	}

	D3D12_SUBRESOURCE_FOOTPRINT D3D12RHI::Impl::footprintOf(const d12::Texture& texture, const uint32_t w, const uint32_t h,
		const uint32_t slices) const
	{
		const bool compressed = isBlockCompressed(texture.desc.format);
		D3D12_SUBRESOURCE_FOOTPRINT footprint{};
		footprint.Format = copyFormat(texture);
		footprint.Width = compressed ? static_cast<UINT>(d12::roundUp(w, 4)) : w;
		footprint.Height = compressed ? static_cast<UINT>(d12::roundUp(h, 4)) : h;
		footprint.Depth = (std::max)(1u, slices);
		footprint.RowPitch = static_cast<UINT>(d12::roundUp(keptRowBytes(texture, w), D3D12_TEXTURE_DATA_PITCH_ALIGNMENT));
		return footprint;
	}

	void D3D12RHI::Impl::writeTexels(const d12::Texture& texture, const void* data, const uint32_t w, const uint32_t h, const uint32_t slices,
		const D3D12_SUBRESOURCE_FOOTPRINT& footprint, uint8_t* out) const
	{
		const size_t givenSlice = givenRowBytes(texture, w) * rowsOf(texture, h);
		const size_t keptSlice = static_cast<size_t>(footprint.RowPitch) * rowsOf(texture, h);
		for (uint32_t s = 0; s < (std::max)(1u, slices); ++s) {
			D3DCommon::copyTexels(texture.info, texture.desc.format, static_cast<const uint8_t*>(data) + givenSlice * s, out + keptSlice * s, w, h,
				footprint.RowPitch);
		}
	}

	void D3D12RHI::Impl::uploadImage(d12::Texture& texture, const uint32_t level, const uint32_t layer, const uint32_t x, const uint32_t y,
		const uint32_t w, const uint32_t h, const uint32_t slices, const void* data)
	{
		const bool volume = texture.desc.dimension == TextureDimension::Tex3D;
		const auto footprint = footprintOf(texture, w, h, slices);
		const size_t bytes = static_cast<size_t>(footprint.RowPitch) * rowsOf(texture, h) * footprint.Depth;
		const auto staged = stage(bytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, false);
		if (!staged) {
			return;
		}
		writeTexels(texture, data, w, h, slices, footprint, staged.data);
		copyImage(texture, level, layer, x, y, footprint, staged.resource, staged.offset);
	}

	void D3D12RHI::Impl::copyImage(d12::Texture& texture, const uint32_t level, const uint32_t layer, const uint32_t x, const uint32_t y,
		const D3D12_SUBRESOURCE_FOOTPRINT& footprint, ID3D12Resource* const source, const uint64_t offset)
	{
		const bool volume = texture.desc.dimension == TextureDimension::Tex3D;
		beginList();
		if (volume) {
			textureState(texture, D3D12_RESOURCE_STATE_COPY_DEST, level, 1);
		}
		else {
			textureState(texture, D3D12_RESOURCE_STATE_COPY_DEST, level, 1, layer, 1);
		}
		flushBarriers();
		D3D12_TEXTURE_COPY_LOCATION dst{};
		dst.pResource = texture.resource.Get();
		dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		dst.SubresourceIndex = volume ? level : subresource(texture, level, layer);
		D3D12_TEXTURE_COPY_LOCATION src{};
		src.pResource = source;
		src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		src.PlacedFootprint.Offset = offset;
		src.PlacedFootprint.Footprint = footprint;
		list->CopyTextureRegion(&dst, x, y, volume ? layer : 0u, &src, nullptr);
	}

	UploadArena::Slice D3D12RHI::Impl::stageOffThread(const size_t size, const size_t align) {
		auto slice = offThreadUploads ? offThreadUploads->take(size, align) : UploadArena::Slice{};
		if (!slice) {
			RhiLog::error("D3D12RHI: no upload memory for a write of %zu bytes off the device's thread", size);
		}
		return slice;
	}

	void D3D12RHI::Impl::copyBufferFrom(const uint32_t id, const size_t offset, const UploadArena::Slice& slice) {
		if (auto* buffer = live(buffers, id)) {
			beginList();
			bufferState(*buffer, D3D12_RESOURCE_STATE_COPY_DEST);
			flushBarriers();
			list->CopyBufferRegion(buffer->resource.Get(), offset, static_cast<ID3D12Resource*>(slice.native), slice.offset, slice.size);
			buffer->readbackStale = true;
		}
		// The next list executed is signalled past everything recorded so far.
		offThreadUploads->giveBack(slice, fenceValue + 1);
	}

	void D3D12RHI::Impl::copyImageFrom(const uint32_t id, const uint32_t level, const uint32_t layer, const uint32_t x, const uint32_t y,
		const D3D12_SUBRESOURCE_FOOTPRINT& footprint, const UploadArena::Slice& slice)
	{
		if (auto* texture = live(textures, id)) {
			copyImage(*texture, level, layer, x, y, footprint, static_cast<ID3D12Resource*>(slice.native), slice.offset);
		}
		offThreadUploads->giveBack(slice, fenceValue + 1);
	}

	void D3D12RHI::Impl::initTexture(d12::Texture& texture) {
		// Targets start as zeros, as on the other backends -- and Direct3D asks a target be cleared before it is first
		// drawn or read, whatever its memory holds.
		const auto& desc = texture.desc;
		const bool volume = desc.dimension == TextureDimension::Tex3D;
		const bool ms = desc.sampleCount > 1;
		beginList();
		for (uint32_t level = 0; level < texture.levels; ++level) {
			if (texture.info.depth && (desc.usage & TextureUsage::DepthStencilAttachment)) {
				D3D12_DEPTH_STENCIL_VIEW_DESC dsv{};
				dsv.Format = texture.info.depthView;
				if (ms) {
					dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY;
					dsv.Texture2DMSArray.ArraySize = texture.layers;
				}
				else {
					dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
					dsv.Texture2DArray.MipSlice = level;
					dsv.Texture2DArray.ArraySize = texture.layers;
				}
				const auto view = dsvPool.alloc();
				device->CreateDepthStencilView(texture.resource.Get(), &dsv, view);
				textureState(texture, D3D12_RESOURCE_STATE_DEPTH_WRITE, level, 1);
				flushBarriers();
				list->ClearDepthStencilView(view, D3D12_CLEAR_FLAG_DEPTH | (texture.info.stencil ? D3D12_CLEAR_FLAG_STENCIL : D3D12_CLEAR_FLAGS(0)),
					0.f, 0, 0, nullptr);
				dsvPool.free(view);
				continue;
			}
			if (texture.renderable && !texture.info.depth) {
				D3D12_RENDER_TARGET_VIEW_DESC rtv{};
				rtv.Format = texture.info.view;
				if (volume) {
					rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D;
					rtv.Texture3D.MipSlice = level;
					rtv.Texture3D.WSize = UINT(-1);
				}
				else if (ms) {
					rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY;
					rtv.Texture2DMSArray.ArraySize = texture.layers;
				}
				else {
					rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
					rtv.Texture2DArray.MipSlice = level;
					rtv.Texture2DArray.ArraySize = texture.layers;
				}
				const auto view = rtvPool.alloc();
				device->CreateRenderTargetView(texture.resource.Get(), &rtv, view);
				textureState(texture, D3D12_RESOURCE_STATE_RENDER_TARGET, level, 1);
				flushBarriers();
				const float black[4] = { 0.f, 0.f, 0.f, 0.f };
				list->ClearRenderTargetView(view, black, 0, nullptr);
				rtvPool.free(view);
			}
		}
	}

	void D3D12RHI::Impl::generateMips(d12::Texture& texture) {
		// Each level drawn from the one before, filtered, as Direct3D 11's GenerateMips does.
		beginList();
		for (uint32_t level = 1; level < texture.levels; ++level) {
			const uint32_t w = (std::max)(1u, texture.desc.width >> level);
			const uint32_t h = (std::max)(1u, texture.desc.height >> level);
			textureState(texture, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, level - 1, 1);
			textureState(texture, D3D12_RESOURCE_STATE_RENDER_TARGET, level, 1);
			flushBarriers();
			D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
			srv.Format = texture.info.view;
			srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			srv.Texture2D.MostDetailedMip = level - 1;
			srv.Texture2D.MipLevels = 1;
			const auto source = cpuViews.alloc();
			device->CreateShaderResourceView(texture.resource.Get(), &srv, source);
			D3D12_RENDER_TARGET_VIEW_DESC rtv{};
			rtv.Format = texture.info.view;
			rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
			rtv.Texture2D.MipSlice = level;
			const auto target = rtvPool.alloc();
			device->CreateRenderTargetView(texture.resource.Get(), &rtv, target);
			list->OMSetRenderTargets(1, &target, FALSE, nullptr);
			drawFullscreen(source, 0, texture.info.view, false, true, w, h);
			cpuViews.free(source);
			rtvPool.free(target);
		}
	}

	bool D3D12RHI::Impl::layOut(const d12::Texture& texture, const std::vector<const void*>& levels, d12::LaidOut& out) const {
		const auto& desc = texture.desc;
		const bool volume = desc.dimension == TextureDimension::Tex3D;
		std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> layouts(levels.size());
		size_t total = 0;
		for (uint32_t level = 0; level < levels.size(); ++level) {
			const uint32_t w = (std::max)(1u, desc.width >> level);
			const uint32_t h = (std::max)(1u, desc.height >> level);
			const uint32_t slices = volume ? (std::max)(1u, desc.depth >> level) : 1u;
			layouts[level].Offset = d12::roundUp(total, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
			layouts[level].Footprint = footprintOf(texture, w, h, slices);
			total = layouts[level].Offset + static_cast<size_t>(layouts[level].Footprint.RowPitch) * rowsOf(texture, h) * slices;
		}
		d12::UploadBuffer memory;
		if (!makeUpload(total, memory)) {
			return false;
		}
		out.copies.clear();
		for (uint32_t level = 0; level < levels.size(); ++level) {
			const uint32_t w = (std::max)(1u, desc.width >> level);
			const uint32_t h = (std::max)(1u, desc.height >> level);
			const uint32_t slices = volume ? (std::max)(1u, desc.depth >> level) : 1u;
			writeTexels(texture, levels[level], w, h, slices, layouts[level].Footprint, memory.data + layouts[level].Offset);
			out.copies.push_back({ subresource(texture, level, 0), layouts[level] });
		}
		memory.resource->Unmap(0, nullptr);
		out.upload = memory.resource;
		return true;
	}

	void D3D12RHI::Impl::copyLaidOut(d12::Texture& texture, d12::LaidOut& laidOut) {
		beginList();
		textureState(texture, D3D12_RESOURCE_STATE_COPY_DEST);
		flushBarriers();
		for (const auto& copy : laidOut.copies) {
			D3D12_TEXTURE_COPY_LOCATION dst{};
			dst.pResource = texture.resource.Get();
			dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
			dst.SubresourceIndex = copy.subresource;
			D3D12_TEXTURE_COPY_LOCATION src{};
			src.pResource = laidOut.upload.Get();
			src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
			src.PlacedFootprint = copy.footprint;
			list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		}
		retireWithNext.push_back(std::move(laidOut.upload));
	}

	// Made by the device on the calling thread, its texels laid out there in an upload buffer of their own. What needs
	// the command list -- a target cleared, the texels copied in, the levels past the first drawn from them -- done by the
	// device's thread before a list can name it.
	TextureHandle D3D12RHI::createTexture(const TextureDesc& asked, const void* data) {
		if (!m->device) {
			return {};
		}
		TextureDesc desc = asked;
		desc.mipLevels = madeMipLevels(asked);
		// The texels every backend takes (takesTexelsAtCreation), the chain built from them where every one builds it.
		const bool given = takesTexelsAtCreation(desc, data);
		const uint32_t levels = desc.mipLevels;
		const auto info = D3DCommon::formatInfo(desc.format);
		bool mips = given && levels > 1 && buildsMipChain(desc.format);
		if (mips) {
			// Drawn by the GPU where its format can be drawn into; else the levels past the first stay zero.
			D3D12_FEATURE_DATA_FORMAT_SUPPORT support{ info.view };
			mips = SUCCEEDED(m->device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)))
				&& (support.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) != 0;
		}
		const bool drawn = (desc.usage & (TextureUsage::ColorAttachment | TextureUsage::DepthStencilAttachment));
		d12::Texture texture;
		d12::LaidOut laidOut;
		if (!m->makeTexture(desc, mips, texture) || (given && !m->layOut(texture, { data }, laidOut)) || !m->makeTextureViews(texture)) {
			return {};
		}
		trackTextureMemory(texture.desc, true);
		TextureHandle handle;
		handle.id = m->textures.store(std::move(texture));
		if (handle && (drawn || given)) {
			m->onDevice([impl = m.get(), id = handle.id, drawn, given, mips, laidOut = std::move(laidOut)]() mutable {
				auto* made = impl->textures.get(id);
				if (!made) {
					return;
				}
				if (drawn) {
					impl->initTexture(*made);
				}
				if (given) {
					impl->copyLaidOut(*made, laidOut);
					if (mips) {
						impl->generateMips(*made);
					}
				}
			});
		}
		return handle;
	}

	// As createTexture makes any texture, with every level given.
	TextureHandle D3D12RHI::createTextureLevels(const TextureDesc& desc, const std::vector<const void*>& levels) {
		const uint32_t levelCount = (std::max)(1u, desc.mipLevels);
		if (!m->device || desc.dimension != TextureDimension::Tex2D || desc.sampleCount > 1 || levels.size() != levelCount
			|| std::find(levels.begin(), levels.end(), nullptr) != levels.end()) {
			return RenderHardwareInterface::createTextureLevels(desc, levels);
		}
		d12::Texture texture;
		d12::LaidOut laidOut;
		if (!m->makeTexture(desc, false, texture) || !m->layOut(texture, levels, laidOut)) {
			return RenderHardwareInterface::createTextureLevels(desc, levels);
		}
		if (!m->makeTextureViews(texture)) {
			return {};
		}
		trackTextureMemory(texture.desc, true);
		TextureHandle handle;
		handle.id = m->textures.store(std::move(texture));
		if (handle) {
			m->onDevice([impl = m.get(), id = handle.id, laidOut = std::move(laidOut)]() mutable {
				if (auto* made = impl->textures.get(id)) {
					impl->copyLaidOut(*made, laidOut);
				}
			});
		}
		return handle;
	}

	void D3D12RHI::Impl::destroyTextureNow(const uint32_t id) {
		if (auto* texture = live(textures, id)) {
			rhi.trackTextureMemory(texture->desc, false);
			cpuViews.free(texture->srv);
			for (const auto& uav : texture->uavs) {
				cpuViews.free(uav);
			}
			retire(texture->resource);
			textures.recycle(id);
		}
	}

	void D3D12RHI::destroyTexture(const TextureHandle texture) {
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

	// The resources, their views and the states they are in traded: a list binds by the handle, looked up as it is
	// replayed (applyBinds), its barriers from the states as they are then.
	void D3D12RHI::exchangeTextures(const TextureHandle texture, const TextureHandle other) {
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
			std::swap(x->planes, y->planes);
			std::swap(x->states, y->states);
			std::swap(x->renderable, y->renderable);
		});
	}

	void D3D12RHI::updateTexture(const TextureHandle tex, const uint32_t x, const uint32_t y, const uint32_t w, const uint32_t h, TextureFormat,
		const void* data, const uint32_t mip, const uint32_t layer)
	{
		const auto* texture = live(m->textures, tex.id);
		if (!texture || !data || w == 0 || h == 0 || mip >= texture->levels) {
			return;
		}
		const uint32_t slices = texture->desc.dimension == TextureDimension::Tex3D ? (std::max)(1u, texture->desc.depth) : texture->layers;
		if (layer >= slices) {
			RhiLog::error("D3D12RHI: updateTexture of layer %u, the texture has %u", layer, slices);
			return;
		}
		if (!onDeviceThread()) {
			// Laid out as Direct3D copies them by the thread asking, straight into the upload memory.
			const auto footprint = m->footprintOf(*texture, w, h, 1);
			const size_t bytes = static_cast<size_t>(footprint.RowPitch) * rowsOf(*texture, h);
			if (const auto slice = m->stageOffThread(bytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT)) {
				m->writeTexels(*texture, data, w, h, 1, footprint, slice.data);
				m->mailbox.post([=, impl = m.get()] { impl->copyImageFrom(tex.id, mip, layer, x, y, footprint, slice); });
			}
			return;
		}
		m->mailbox.drain();
		if (auto* made = live(m->textures, tex.id)) {
			m->uploadImage(*made, mip, layer, x, y, w, h, 1, data);
		}
	}

	void D3D12RHI::updateCubeFace(const TextureHandle tex, const uint32_t face, const uint32_t mip, const void* data) {
		const auto* texture = live(m->textures, tex.id);
		if (!texture || !data || face >= 6 || mip >= texture->levels || texture->desc.dimension != TextureDimension::Cube) {
			return;
		}
		const uint32_t w = (std::max)(1u, texture->desc.width >> mip);
		const uint32_t h = (std::max)(1u, texture->desc.height >> mip);
		if (!onDeviceThread()) {
			const auto footprint = m->footprintOf(*texture, w, h, 1);
			const size_t bytes = static_cast<size_t>(footprint.RowPitch) * rowsOf(*texture, h);
			if (const auto slice = m->stageOffThread(bytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT)) {
				m->writeTexels(*texture, data, w, h, 1, footprint, slice.data);
				m->mailbox.post([=, impl = m.get()] { impl->copyImageFrom(tex.id, mip, face, 0, 0, footprint, slice); });
			}
			return;
		}
		m->mailbox.drain();
		if (auto* made = live(m->textures, tex.id)) {
			m->uploadImage(*made, mip, face, 0, 0, w, h, 1, data);
		}
	}

	uint64_t D3D12RHI::getNativeTextureId(const TextureHandle tex) const {
		const auto* texture = live(m->textures, tex.id);
		return texture ? reinterpret_cast<uint64_t>(texture->resource.Get()) : 0;
	}

	// ---- Samplers ----

	SamplerHandle D3D12RHI::createSampler(const SamplerDesc& desc) {
		if (!m->device) {
			return {};
		}
		const bool anisotropic = desc.maxAnisotropy > 1.f;
		const bool compare = desc.compareOp != CompareOp::None;
		D3D12_SAMPLER_DESC sd{};
		sd.Filter = static_cast<D3D12_FILTER>(D3DCommon::filter(desc, anisotropic));
		sd.AddressU = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(D3DCommon::addressMode(desc.addressU));
		sd.AddressV = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(D3DCommon::addressMode(desc.addressV));
		sd.AddressW = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(D3DCommon::addressMode(desc.addressW));
		sd.MaxAnisotropy = anisotropic ? static_cast<UINT>((std::min)(desc.maxAnisotropy, 16.f)) : 1u;
		sd.ComparisonFunc = compare ? static_cast<D3D12_COMPARISON_FUNC>(D3DCommon::compareFunc(desc.compareOp)) : D3D12_COMPARISON_FUNC_NEVER;
		D3DCommon::borderColor(desc.borderColor, sd.BorderColor);
		sd.MinLOD = 0.f;
		// Without mip filtering only the first level, as on the other backends.
		sd.MaxLOD = filterMips(desc.minFilter) ? D3D12_FLOAT32_MAX : 0.f;
		d12::Sampler sampler;
		sampler.desc = desc;
		sampler.cpu = m->cpuSamplers.alloc();
		if (!sampler.cpu.ptr) {
			return {};
		}
		m->device->CreateSampler(&sd, sampler.cpu);
		sampler.serial = m->samplerSerial.fetch_add(1, std::memory_order_relaxed) + 1;
		SamplerHandle handle;
		handle.id = m->samplers.store(std::move(sampler));
		return handle;
	}

	void D3D12RHI::destroySampler(const SamplerHandle sampler) {
		m->onDevice([impl = m.get(), id = sampler.id] {
			if (auto* s = impl->samplers.get(id)) {
				impl->cpuSamplers.free(s->cpu);
				impl->samplers.recycle(id);
			}
		});
	}

	uint32_t D3D12RHI::Impl::samplerTable(const std::vector<uint32_t>& serials, const std::vector<D3D12_CPU_DESCRIPTOR_HANDLE>& cpu) {
		if (const auto it = samplerTables.find(serials); it != samplerTables.end()) {
			return it->second;
		}
		const auto count = static_cast<uint32_t>(cpu.size());
		if (samplerTop + count > d12::kGpuSamplers) {
			RhiLog::error("D3D12RHI: the shader-visible samplers are full");
			return UINT32_MAX;
		}
		for (uint32_t i = 0; i < count; ++i) {
			device->CopyDescriptorsSimple(1, gpuSamplerCpu(samplerTop + i), cpu[i], D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
		}
		const uint32_t first = samplerTop;
		samplerTables.emplace(serials, first);
		samplerTop += count;
		return first;
	}

	// ---- Framebuffers ----

	FramebufferHandle D3D12RHI::createFramebuffer(const FramebufferDesc& desc) {
		if (!m->device) {
			return {};
		}
		d12::Framebuffer fb;
		fb.desc = desc;
		const auto release = [&] {
			for (const auto& rtv : fb.rtvs) {
				m->rtvPool.free(rtv);
			}
			if (fb.hasDsv) {
				m->dsvPool.free(fb.dsv);
			}
		};
		for (const auto& attachment : desc.colorAttachments) {
			auto* texture = live(m->textures, attachment.texture.id);
			if (!texture || !(texture->desc.usage & TextureUsage::ColorAttachment)) {
				RhiLog::error("D3D12RHI: a framebuffer's colour attachment is not a colour target");
				release();
				return {};
			}
			const bool all = attachment.layer == UINT32_MAX;
			const bool volume = texture->desc.dimension == TextureDimension::Tex3D;
			const uint32_t slices = volume ? (std::max)(1u, texture->desc.depth >> attachment.mipLevel) : texture->layers;
			if (!all && attachment.layer >= slices) {
				RhiLog::error("D3D12RHI: a framebuffer's attachment at layer %u, the texture has %u", attachment.layer, slices);
				release();
				return {};
			}
			D3D12_RENDER_TARGET_VIEW_DESC rtv{};
			rtv.Format = texture->info.view;
			if (volume) {
				rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D;
				rtv.Texture3D.MipSlice = attachment.mipLevel;
				rtv.Texture3D.FirstWSlice = all ? 0u : attachment.layer;
				rtv.Texture3D.WSize = all ? UINT(-1) : 1u;
			}
			else if (texture->desc.sampleCount > 1) {
				rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY;
				rtv.Texture2DMSArray.FirstArraySlice = all ? 0u : attachment.layer;
				rtv.Texture2DMSArray.ArraySize = all ? texture->layers : 1u;
			}
			else {
				rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
				rtv.Texture2DArray.MipSlice = attachment.mipLevel;
				rtv.Texture2DArray.FirstArraySlice = all ? 0u : attachment.layer;
				rtv.Texture2DArray.ArraySize = all ? texture->layers : 1u;
			}
			const auto view = m->rtvPool.alloc();
			m->device->CreateRenderTargetView(texture->resource.Get(), &rtv, view);
			fb.rtvs.push_back(view);
		}
		if (desc.depthStencilAttachment) {
			const auto& attachment = *desc.depthStencilAttachment;
			auto* texture = live(m->textures, attachment.texture.id);
			if (!texture || !texture->info.depth) {
				RhiLog::error("D3D12RHI: a framebuffer's depth attachment is not a depth texture");
				release();
				return {};
			}
			const bool all = attachment.layer == UINT32_MAX;
			if (!all && attachment.layer >= texture->layers) {
				RhiLog::error("D3D12RHI: a framebuffer's depth at layer %u, the texture has %u", attachment.layer, texture->layers);
				release();
				return {};
			}
			D3D12_DEPTH_STENCIL_VIEW_DESC dsv{};
			dsv.Format = texture->info.depthView;
			if (texture->desc.sampleCount > 1) {
				dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY;
				dsv.Texture2DMSArray.FirstArraySlice = all ? 0u : attachment.layer;
				dsv.Texture2DMSArray.ArraySize = all ? texture->layers : 1u;
			}
			else {
				dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
				dsv.Texture2DArray.MipSlice = attachment.mipLevel;
				dsv.Texture2DArray.FirstArraySlice = all ? 0u : attachment.layer;
				dsv.Texture2DArray.ArraySize = all ? texture->layers : 1u;
			}
			fb.dsv = m->dsvPool.alloc();
			fb.hasDsv = true;
			m->device->CreateDepthStencilView(texture->resource.Get(), &dsv, fb.dsv);
		}
		FramebufferHandle handle;
		handle.id = m->framebuffers.store(std::move(fb));
		return handle;
	}

	void D3D12RHI::destroyFramebuffer(const FramebufferHandle framebuffer) {
		m->onDevice([impl = m.get(), id = framebuffer.id] {
			if (auto* fb = impl->framebuffers.get(id)) {
				for (const auto& rtv : fb->rtvs) {
					impl->rtvPool.free(rtv);
				}
				if (fb->hasDsv) {
					impl->dsvPool.free(fb->dsv);
				}
				impl->framebuffers.recycle(id);
			}
		});
	}

	// ---- Passes and descriptor sets: as recorded ----

	RenderPassHandle D3D12RHI::createRenderPass(const RenderPassDesc& desc) {
		return m->rec.createRenderPass(desc);
	}

	void D3D12RHI::destroyRenderPass(const RenderPassHandle renderPass) {
		m->onDevice([impl = m.get(), renderPass] { impl->rec.destroyRenderPass(renderPass); });
	}

	DescriptorSetLayoutHandle D3D12RHI::createDescriptorSetLayout(const DescriptorSetLayoutDesc& desc) {
		return m->rec.createLayout(desc);
	}

	void D3D12RHI::destroyDescriptorSetLayout(const DescriptorSetLayoutHandle layout) {
		m->onDevice([impl = m.get(), layout] { impl->rec.destroyLayout(layout); });
	}

	DescriptorSetHandle D3D12RHI::allocateDescriptorSet(const DescriptorSetLayoutHandle layout) {
		return m->rec.allocateSet(layout);
	}

	void D3D12RHI::freeDescriptorSet(const DescriptorSetHandle set) {
		m->onDevice([impl = m.get(), set] { impl->rec.freeSet(set); });
	}

	void D3D12RHI::updateDescriptorSets(const std::vector<WriteDescriptor>& writes) {
		if (!onDeviceThread()) {
			m->mailbox.post([impl = m.get(), writes] { impl->rec.updateSets(writes); });
			return;
		}
		m->mailbox.drain();
		m->rec.updateSets(writes);
	}
}
#endif
