#include "renderModule/Limbs.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iterator>

#include "core/FileSystem.h"
#include "core/Params.h"
#include "logsModule/logger.h"

namespace SFE::Render {
	namespace {
		constexpr size_t kLeastCapacity = 4096;

		// What all limbs are moved by (record 0, sfe_wind.glsl's `numbers`). The converter gives each limb its lean and
		// beat as a beam of its wood (scripts/tree_lab/to_model.py's Limbs): these scale them all, for the eye.
		float& lean() {
			static float& value = Params::value("Wind", "limbs lean", 1.f,
				{ .help = "How far the plants' limbs lean in the wind, against the lean each is given as a beam of its wood.", .min = 0.f, .max = 4.f });
			return value;
		}
		float& pace() {
			static float& value = Params::value("Wind", "limbs pace", 1.f,
				{ .help = "How fast the limbs swing and the leaves flutter, against their own beats.", .min = 0.1f, .max = 4.f });
			return value;
		}
		float& flutter() {
			static float& value = Params::value("Wind", "leaves flutter", 1.f,
				{ .help = "How far a sprig of leaves turns about its stalk, against the turn it is given.", .min = 0.f, .max = 4.f });
			return value;
		}
		float& swing() {
			static float& value = Params::value("Wind", "limbs swing", 0.35f,
				{ .help = "How far a limb swings about its lean at its own beat, a share of its lean.", .min = 0.f, .max = 1.5f });
			return value;
		}
		float& fullWind() {
			static float& value = Params::value("Wind", "full wind", 15.f,
				{ .help = "Metres a second of the wind at strength 1: a limb leans as the square of the speed.", .min = 1.f, .max = 40.f });
			return value;
		}

		Limbs::Record numbers() {
			Limbs::Record record;
			record.pivot[0] = lean();
			record.pivot[1] = pace();
			record.pivot[2] = flutter();
			record.holder = swing();
			record.axis[0] = fullWind();
			return record;
		}

		size_t capacityFor(const size_t records) {
			size_t capacity = kLeastCapacity;
			while (capacity < records) {
				capacity *= 2;
			}
			return capacity;
		}

		BufferHandle makeBuffer(RenderHardwareInterface& rhi, const std::vector<Limbs::Record>& records) {
			BufferDesc desc;
			desc.size = records.size() * sizeof(Limbs::Record);
			desc.usage = BufferUsage::Storage;
			desc.cpuAccess = CpuAccess::None;
			desc.debugName = "Limbs";
			return rhi.createBuffer(desc, records.data());
		}
	}

	Limbs& Limbs::instance() {
		static Limbs limbs;
		return limbs;
	}

	bool Limbs::read(const std::vector<unsigned char>& bytes, std::vector<Record>& out) {
		constexpr size_t kHead = 8 + sizeof(uint32_t);
		if (bytes.size() < kHead || std::memcmp(bytes.data(), kMagic, 8) != 0) {
			return false;
		}
		uint32_t count = 0;
		std::memcpy(&count, bytes.data() + 8, sizeof(count));
		if (bytes.size() != kHead + static_cast<size_t>(count) * sizeof(Record)) {
			return false;
		}
		out.resize(count);
		if (count) {
			std::memcpy(out.data(), bytes.data() + kHead, static_cast<size_t>(count) * sizeof(Record));
		}
		return true;
	}

	void Limbs::place(std::vector<Record>& records, const uint32_t first) {
		const auto count = static_cast<float>(records.size());
		for (auto& record : records) {
			// A holder past the file's limbs is none: a walk never leaves the model's own.
			record.holder = record.holder >= 0.f && record.holder < count ? static_cast<float>(first) + std::round(record.holder) : 0.f;
		}
	}

	void Limbs::point(std::vector<Vertex3D>& vertices, const uint32_t first, const uint32_t count) {
		for (auto& vertex : vertices) {
			auto& colour = vertex.color;
			if (std::abs(colour.w - 1.f) > 1e-3f) {
				continue;
			}
			const auto digit = [](const float share) { return static_cast<uint32_t>((std::max)(std::floor(share * 256.f), 0.f)); };
			const uint32_t limb = digit(colour.x) + 256u * digit(colour.y);
			if (limb >= count) {
				continue;
			}
			colour.x = static_cast<float>(first + limb);
			colour.w = kMarker;
		}
	}

	bool Limbs::attach(const std::string& path, const std::vector<std::vector<Vertex3D>*>& meshes) {
		auto file = FileSystem::resolve(path);
		file.replace_extension(".limbs");
		std::error_code error;
		if (!std::filesystem::is_regular_file(file, error)) {
			return false;
		}
		std::ifstream in(file, std::ios::binary);
		const std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		std::vector<Record> records;
		if (!read(bytes, records)) {
			LogsModule::Logger::LOG_ERROR("Limbs: %s is not a limbs file; the model stands still in the wind", file.string().c_str());
			return false;
		}
		uint32_t first = 0;
		{
			std::lock_guard lock(mMutex);
			first = static_cast<uint32_t>(mRecords.size());
			place(records, first);
			mRecords.insert(mRecords.end(), records.begin(), records.end());
		}
		for (auto* vertices : meshes) {
			point(*vertices, first, static_cast<uint32_t>(records.size()));
		}
		return true;
	}

	void Limbs::create(RenderHardwareInterface& rhi) {
		std::lock_guard lock(mMutex);
		if (mRhi) {
			LogsModule::Logger::LOG_ERROR("Limbs: made a second time; the first stands");
			return;
		}
		mRhi = &rhi;
		mRecords[0] = numbers();
		mCapacity = capacityFor(mRecords.size());
		auto whole = mRecords;
		whole.resize(mCapacity);
		mBuffer = makeBuffer(rhi, whole);
		mSent = mRecords.size();
	}

	void Limbs::upload() {
		std::lock_guard lock(mMutex);
		if (!mRhi) {
			return;
		}
		const auto now = numbers();
		const bool moved = std::memcmp(&now, &mRecords[0], sizeof(Record)) != 0;
		mRecords[0] = now;
		if (mRecords.size() > mCapacity) {
			mCapacity = capacityFor(mRecords.size());
			auto whole = mRecords;
			whole.resize(mCapacity);
			mRhi->destroyBuffer(mBuffer);
			mBuffer = makeBuffer(*mRhi, whole);
			mSent = mRecords.size();
			return;
		}
		if (moved) {
			mRhi->updateBuffer(mBuffer, 0, sizeof(Record), mRecords.data());
		}
		if (mSent < mRecords.size()) {
			mRhi->updateBuffer(mBuffer, mSent * sizeof(Record), (mRecords.size() - mSent) * sizeof(Record), mRecords.data() + mSent);
			mSent = mRecords.size();
		}
	}

	void Limbs::destroy() {
		std::lock_guard lock(mMutex);
		if (mRhi && mBuffer) {
			mRhi->destroyBuffer(mBuffer);
		}
		mBuffer = {};
		mRhi = nullptr;
		mCapacity = 0;
		mSent = 0;
		mRecords.assign(1, Record{});
		mBound.clear();
	}

	BufferHandle Limbs::buffer() const {
		std::lock_guard lock(mMutex);
		return mBuffer;
	}

	void Limbs::bind(RenderHardwareInterface& rhi, const DescriptorSetHandle set) {
		const auto buffer = this->buffer();
		if (!set || !buffer) {
			return;
		}
		{
			std::lock_guard lock(mMutex);
			const auto [bound, fresh] = mBound.try_emplace(set.id, buffer.id);
			if (!fresh && bound->second == buffer.id) {
				return;
			}
			bound->second = buffer.id;
		}
		rhi.updateDescriptorSets({ { .set = set, .binding = 38, .buffers{ { buffer } } } });
	}

	size_t Limbs::count() const {
		std::lock_guard lock(mMutex);
		return mRecords.size();
	}
}
