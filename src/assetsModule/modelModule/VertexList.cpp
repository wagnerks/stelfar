#include "VertexList.h"

#include <list>
#include <mutex>
#include <unordered_map>

#include <meshoptimizer.h>

#include "logsModule/logger.h"

namespace SFE::VertexPacking {
	namespace {
		using Bytes = std::shared_ptr<const std::vector<unsigned char>>;

		// What was unpacked last, the latest first, and what of the rest someone still holds: read again, it is given as
		// it is. The packed ones are held weakly: a mesh gone, its key is none's.
		struct Unpacked {
			struct One {
				std::weak_ptr<const Packed> of;
				Bytes bytes;
			};
			std::mutex mutex;
			std::list<One> kept;
			size_t bytes = 0;
			std::unordered_map<const Packed*, std::pair<std::weak_ptr<const Packed>, std::weak_ptr<const std::vector<unsigned char>>>> held;
		};

		Unpacked& unpacked() {
			static Unpacked all;
			return all;
		}
	}

	std::shared_ptr<const Packed> pack(const void* vertices, const size_t count, const size_t stride) {
		auto made = std::make_shared<Packed>();
		made->count = count;
		made->stride = stride;
		if (count > 0) {
			made->bytes.resize(meshopt_encodeVertexBufferBound(count, stride));
			made->bytes.resize(meshopt_encodeVertexBuffer(made->bytes.data(), made->bytes.size(), vertices, count, stride));
			made->bytes.shrink_to_fit();
		}
		return made;
	}

	std::shared_ptr<const Packed> packed(const size_t count, const size_t stride, std::vector<unsigned char> bytes) {
		auto made = std::make_shared<Packed>();
		made->count = count;
		made->stride = stride;
		made->bytes = std::move(bytes);
		return made;
	}

	Bytes unpack(const std::shared_ptr<const Packed>& packed) {
		if (!packed) {
			return {};
		}
		auto& all = unpacked();
		{
			std::lock_guard lock(all.mutex);
			if (const auto found = all.held.find(packed.get()); found != all.held.end() && found->second.first.lock() == packed) {
				if (auto bytes = found->second.second.lock()) {
					return bytes;
				}
			}
		}
		auto made = std::make_shared<std::vector<unsigned char>>(packed->count * packed->stride);
		if (packed->count > 0 && meshopt_decodeVertexBuffer(made->data(), packed->count, packed->stride, packed->bytes.data(), packed->bytes.size()) != 0) {
			LogsModule::Logger::LOG_ERROR("VertexList: %zu packed vertices do not unpack", packed->count);
			return {};
		}
		// Let go of outside the lock: the last of many MiB takes its time.
		std::list<Unpacked::One> past;
		std::lock_guard lock(all.mutex);
		if (all.held.size() > 4096) {
			std::erase_if(all.held, [](const auto& one) { return one.second.second.expired(); });
		}
		all.held[packed.get()] = { packed, made };
		// One larger than all that is kept is only whoever's reads it.
		if (made->size() <= kKept) {
			all.kept.push_front({ packed, made });
			all.bytes += made->size();
			while (all.bytes > kKept) {
				all.bytes -= all.kept.back().bytes->size();
				past.splice(past.begin(), all.kept, std::prev(all.kept.end()));
			}
		}
		return made;
	}

	size_t kept() {
		auto& all = unpacked();
		std::lock_guard lock(all.mutex);
		return all.bytes;
	}
}
