#include "renderModule/Limbs.h"

#include "renderModule/BufferRoom.h"
#include <algorithm>
#include <cmath>
#include <cstring>

#include "core/FileSystem.h"
#include "core/Params.h"
#include "logsModule/logger.h"
#include "renderModule/LimbRule.h"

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
		float& unseen() {
			static float& value = Params::value("Wind", "unseen motion", 0.125f,
				{ .help = "Pixels of a screen 1080 lines high under which what the wind moves a limb's vertex by from one frame to the next "
					"is left out of its motion: its last frame's sway not worked out again (g_buffer's vertices, sfe_wind.glsl's "
					"sfeWindLimbsSpeed). 0: worked out for every one.", .min = 0.f, .max = 2.f });
			return value;
		}
		float& fullWind() {
			static float& value = Params::value("Wind", "full wind", 15.f,
				{ .help = "Metres a second of the wind at strength 1: a limb leans as the square of the speed.", .min = 1.f, .max = 40.f });
			return value;
		}

		SfeLimb numbers() {
			SfeLimb record{};
			record.pivot[0] = lean();
			record.pivot[1] = pace();
			record.pivot[2] = flutter();
			record.holder = swing();
			record.axis[0] = fullWind();
			record.axis[1] = unseen();
			return record;
		}

		// The limb a colour names in the model's file (COLOR_0's red and green, two base-256 digits), when its alpha says
		// it names one (1); false for none.
		bool named(const Math::Vec4& colour, uint32_t& limb) {
			if (std::abs(colour.w - 1.f) > 1e-3f) {
				return false;
			}
			const auto digit = [](const float share) { return static_cast<uint32_t>((std::max)(std::floor(share * 256.f), 0.f)); };
			limb = digit(colour.x) + 256u * digit(colour.y);
			return true;
		}

		size_t capacityFor(const size_t records) {
			return roomWithSpare(records, kLeastCapacity);
		}

		BufferHandle makeBuffer(RenderHardwareInterface& rhi, const std::vector<SfeLimb>& records) {
			BufferDesc desc;
			desc.size = records.size() * sizeof(SfeLimb);
			desc.usage = BufferUsage::Storage;
			desc.cpuAccess = CpuAccess::None;
			desc.debugName = "Limbs";
			desc.always = "every copy that sways is moved by it";
			return rhi.createBuffer(desc, records.data());
		}
	}

	Limbs& Limbs::instance() {
		static Limbs limbs;
		return limbs;
	}

	bool Limbs::read(const std::vector<unsigned char>& bytes, std::vector<SfeLimb>& out) {
		constexpr size_t kHead = 8 + sizeof(uint32_t);
		if (bytes.size() < kHead || std::memcmp(bytes.data(), kMagic, 8) != 0) {
			return false;
		}
		uint32_t count = 0;
		std::memcpy(&count, bytes.data() + 8, sizeof(count));
		if (bytes.size() != kHead + static_cast<size_t>(count) * sizeof(SfeLimb)) {
			return false;
		}
		out.resize(count);
		if (count) {
			std::memcpy(out.data(), bytes.data() + kHead, static_cast<size_t>(count) * sizeof(SfeLimb));
		}
		return true;
	}

	void Limbs::place(std::vector<SfeLimb>& records, const uint32_t first) {
		const auto count = static_cast<float>(records.size());
		for (auto& record : records) {
			// A holder past the file's limbs is none: a walk never leaves the model's own.
			record.holder = record.holder >= 0.f && record.holder < count ? static_cast<float>(first) + std::round(record.holder) : 0.f;
		}
	}

	void Limbs::point(std::vector<Vertex3D>& vertices, const uint32_t first, const uint32_t count) {
		for (auto& vertex : vertices) {
			auto& colour = vertex.color;
			uint32_t limb = 0;
			if (!named(colour, limb) || limb >= count) {
				continue;
			}
			colour.x = static_cast<float>(first + limb);
			colour.w = kMarker;
		}
	}

	void Limbs::speedSums(std::vector<SfeLimb>& records, const std::vector<std::vector<Vertex3D>*>& meshes) {
		using LimbRule::vec3;
		const auto count = records.size();
		const auto pivotOf = [&records](const size_t limb) {
			return vec3{ records[limb].pivot[0], records[limb].pivot[1], records[limb].pivot[2] };
		};
		const auto length = [](const vec3 v) { return std::sqrt(LimbRule::dot(v, v)); };
		// Each limb's vertices, at rest.
		std::vector<std::vector<vec3>> on(count);
		for (const auto* vertices : meshes) {
			for (const auto& vertex : *vertices) {
				uint32_t limb = 0;
				if (named(vertex.color, limb) && limb < count) {
					on[limb].push_back(vertex.position);
				}
			}
		}
		std::vector<float> far;
		for (size_t limb = 0; limb < count; ++limb) {
			auto& sums = records[limb].sums;
			std::fill(sums, sums + 3, 0.f);
			const auto& points = on[limb];
			// How far each point can be from the pivot of the limb it is turned about: from its own, as it is; from each
			// holder's, as far again as the pivot it was turned about last, the finer turns keeping it as far from theirs.
			far.resize(points.size());
			for (size_t i = 0; i < points.size(); ++i) {
				far[i] = length(points[i] - pivotOf(limb));
			}
			size_t at = limb;
			for (int depth = 1; depth < LimbRule::kSfeLimbDepth && !points.empty(); ++depth) {
				// As placed (place): a holder before none or past the file's limbs is none.
				const float holder = records[at].holder;
				if (!(holder >= 0.f) || holder >= static_cast<float>(count)) {
					break;
				}
				const auto next = static_cast<size_t>(std::round(holder));
				const float gap = length(pivotOf(at) - pivotOf(next));
				const auto& held = records[next];
				const vec3 axis{ held.axis[0], held.axis[1], held.axis[2] };
				const float reach = (std::max)(LimbRule::dot(axis, axis), 1e-8f);
				float most = 0.f;
				for (size_t i = 0; i < points.size(); ++i) {
					far[i] += gap;
					const float share = LimbRule::sfeLimbShare(LimbRule::dot(points[i] - pivotOf(next), axis) / reach, held.bend);
					most = (std::max)(most, share * far[i]);
				}
				sums[0] += most * std::abs(held.lean);
				sums[1] += most * std::abs(held.lean * held.hz);
				sums[2] += most * std::abs(held.flutter * held.flutterHz);
				at = next;
			}
		}
	}

	bool Limbs::attach(const std::string& path, const std::vector<VertexList<Vertex3D>*>& lists) {
		auto file = FileSystem::resolve(path);
		file.replace_extension(".limbs");
		std::error_code error;
		if (!std::filesystem::is_regular_file(file, error)) {
			return false;
		}
		const auto found = FileSystem::readBytes(file.string());
		const std::vector<unsigned char> bytes(found.begin(), found.end());
		std::vector<SfeLimb> records;
		if (!read(bytes, records)) {
			LogsModule::Logger::LOG_ERROR("Limbs: %s is not a limbs file; the model stands still in the wind", file.string().c_str());
			return false;
		}
		std::vector<std::vector<Vertex3D>*> meshes;
		for (auto* list : lists) {
			meshes.push_back(&list->edit());
		}
		speedSums(records, meshes);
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
		const bool moved = std::memcmp(&now, &mRecords[0], sizeof(SfeLimb)) != 0;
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
			mRhi->updateBuffer(mBuffer, 0, sizeof(SfeLimb), mRecords.data());
		}
		if (mSent < mRecords.size()) {
			mRhi->updateBuffer(mBuffer, mSent * sizeof(SfeLimb), (mRecords.size() - mSent) * sizeof(SfeLimb), mRecords.data() + mSent);
			mSent = mRecords.size();
		}
	}

	void Limbs::destroy() {
		letGoOfDevice();
		std::lock_guard lock(mMutex);
		mRecords.assign(1, SfeLimb{});
	}
	void Limbs::letGoOfDevice() {
		std::lock_guard lock(mMutex);
		if (mRhi && mBuffer) {
			mRhi->destroyBuffer(mBuffer);
		}
		mBuffer = {};
		mRhi = nullptr;
		mCapacity = 0;
		mSent = 0;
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
