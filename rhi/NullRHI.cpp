#include "rhi/NullRHI.h"

#include <algorithm>
#include <cstring>

#include "rhi/RhiLog.h"

namespace SFE::Render {
	namespace {
		// `size` bytes from `offset` within `total`, with no sum that could wrap; told as an error where not, as a backend's
		// validation tells it, so a test that keeps contents fails on it.
		bool inside(const char* what, const size_t offset, const size_t size, const size_t total) {
			if (offset <= total && size <= total - offset) {
				return true;
			}
			RhiLog::error("NullRHI: %s of %zu bytes at %zu past the buffer's %zu", what, size, offset, total);
			return false;
		}
	}

	size_t NullRHI::live(const Kind kind) const {
		std::lock_guard lock(mLiveMutex);
		return mLive[static_cast<size_t>(kind)].size();
	}

	uint32_t NullRHI::made(const Kind kind) {
		const uint32_t id = nextId();
		std::lock_guard lock(mLiveMutex);
		mLive[static_cast<size_t>(kind)].insert(id);
		return id;
	}

	void NullRHI::gone(const Kind kind, const uint32_t id) {
		std::lock_guard lock(mLiveMutex);
		mLive[static_cast<size_t>(kind)].erase(id);
	}

	BufferHandle NullRHI::createBuffer(const BufferDesc& desc, const void* initialData) {
		const BufferHandle handle{ made(Kind::Buffer) };
		{
			std::lock_guard lock(mBuffersMutex);
			mBufferSizes[handle.id] = desc.size;
		}
		if (initialData) {
			updateBuffer(handle, 0, desc.size, initialData);
		}
		return handle;
	}

	uint8_t* NullRHI::bytesOf(const uint32_t id) {
		const auto size = mBufferSizes.find(id);
		if (size == mBufferSizes.end()) {
			return nullptr;
		}
		auto& memory = mMapped[id];
		memory.resize(size->second);
		return memory.data();
	}

	void NullRHI::updateBuffer(const BufferHandle buffer, const size_t offset, const size_t size, const void* data) {
		if (!mKeep || !data || size == 0) {
			return;
		}
		std::lock_guard lock(mBuffersMutex);
		if (auto* bytes = bytesOf(buffer.id); bytes && inside("updateBuffer", offset, size, mBufferSizes[buffer.id])) {
			std::memcpy(bytes + offset, data, size);
		}
	}

	void NullRHI::cmdCopyBuffer(CommandListHandle, const BufferHandle source, const BufferHandle destination, const size_t sourceOffset,
		const size_t destinationOffset, const size_t size) {
		if (!mKeep || size == 0) {
			return;
		}
		std::lock_guard lock(mBuffersMutex);
		auto* from = bytesOf(source.id);
		auto* to = bytesOf(destination.id);
		if (from && to && inside("cmdCopyBuffer's source", sourceOffset, size, mBufferSizes[source.id])
			&& inside("cmdCopyBuffer's destination", destinationOffset, size, mBufferSizes[destination.id])) {
			std::memmove(to + destinationOffset, from + sourceOffset, size);
		}
	}

	std::vector<uint8_t> NullRHI::contents(const BufferHandle buffer, const size_t offset, const size_t size) {
		std::lock_guard lock(mBuffersMutex);
		const auto known = mBufferSizes.find(buffer.id);
		if (known == mBufferSizes.end() || offset >= known->second) {
			return {};
		}
		std::vector<uint8_t> out((std::min)(size, known->second - offset), 0);
		if (const auto kept = mMapped.find(buffer.id); kept != mMapped.end() && kept->second.size() >= offset + out.size()) {
			std::copy_n(kept->second.begin() + static_cast<std::ptrdiff_t>(offset), out.size(), out.begin());
		}
		return out;
	}

	void NullRHI::destroyBuffer(const BufferHandle handle) {
		gone(Kind::Buffer, handle.id);
		std::lock_guard lock(mBuffersMutex);
		mBufferSizes.erase(handle.id);
		mMapped.erase(handle.id);
	}

	void* NullRHI::mapBuffer(const BufferHandle handle, MapMode) {
		// The device's thread's, as on every backend (RenderHardwareInterface::mapBuffer).
		if (!onDeviceThread()) {
			RhiLog::error("NullRHI: a buffer mapped off the device's thread");
			return nullptr;
		}
		std::lock_guard lock(mBuffersMutex);
		const auto size = mBufferSizes.find(handle.id);
		if (size == mBufferSizes.end()) {
			return nullptr;
		}
		auto& memory = mMapped[handle.id];
		memory.resize(size->second);
		return memory.data();
	}

	TransientAllocation NullRHI::allocTransient(const size_t size) {
		auto& memory = mTransient.emplace_back(size == 0 ? 1 : size);
		return { mTransientBuffer, 0, memory.data() };
	}

	void NullRHI::beginFrame() {
		mTransient.clear();
	}
}
