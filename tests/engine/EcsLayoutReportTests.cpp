#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

#include <ecss/Registry.h>

#include "componentsModule/TransformComponent.h"

// What the components' layout costs a system's walk, at counts from the game's to a million: the engine's transform read
// through ecss's views, the same components in a plain vector (their layout alone), their hot field alone in a vector of
// its own (the split a field-wise layout would make), a pair of components joined by id or grouped into one array, and
// lookups by id. Each warm (the pass run again) and cold (the caches cleared first). A report, not a check: set
// SFE_ECS_LAYOUT_REPORT to run it.
namespace {
	using Clock = std::chrono::steady_clock;
	using SFE::ComponentsModule::TransformMatComp;

	// The engine's transform as it lies in memory, read without its lock: its layout is what is measured, not the lock.
	class Laid : public ecss::ComponentInterface {
	public:
		explicit Laid(const ecss::SectorId id) : ComponentInterface(id) {}
		const SFE::Math::Mat4& getTransform() const { return mTransform; }
		void setTransform(const SFE::Math::Mat4& transform) { mTransform = transform; }

	private:
		bool mDirty = true;
		SFE::Math::Quaternion<float> mRotateQuaternion;
		SFE::Math::Mat4 mTransform = SFE::Math::Mat4{ 1.f };
		SFE::Math::Vec3 mPos = { 0.f }, mScale = { 1.f }, mRotate = { 0.f };
	};
	static_assert(sizeof(Laid) == sizeof(TransformComponent));

	std::vector<char>& flusher() {
		static std::vector<char> bytes(256u << 20, 1);
		return bytes;
	}
	void flushCaches() {
		auto& bytes = flusher();
		volatile char sink = 0;
		for (size_t i = 0; i < bytes.size(); i += 64) {
			bytes[i] = static_cast<char>(bytes[i] + 1);
			sink = sink + bytes[i];
		}
	}

	// Nanoseconds an entity of one pass: warm the least of several after one unmeasured, cold the least of three after
	// the caches were cleared.
	template<typename Pass>
	std::pair<double, double> measure(size_t count, Pass&& pass) {
		const int runs = count >= (1u << 20) ? 5 : count >= (1u << 16) ? 20 : 200;
		pass();
		double warm = 1e30;
		for (int r = 0; r < runs; ++r) {
			const auto t0 = Clock::now();
			pass();
			warm = (std::min)(warm, std::chrono::duration<double, std::nano>(Clock::now() - t0).count());
		}
		double cold = 1e30;
		for (int r = 0; r < 3; ++r) {
			flushCaches();
			const auto t0 = Clock::now();
			pass();
			cold = (std::min)(cold, std::chrono::duration<double, std::nano>(Clock::now() - t0).count());
		}
		return { warm / static_cast<double>(count), cold / static_cast<double>(count) };
	}
}

TEST(EcsLayoutReport, Iteration) {
	if (!std::getenv("SFE_ECS_LAYOUT_REPORT")) {
		GTEST_SKIP() << "set SFE_ECS_LAYOUT_REPORT to measure";
	}
	std::printf("ns an entity, warm / cold; TransformComponent %zu B, TransformMatComp %zu B\n", sizeof(Laid),
		sizeof(TransformMatComp));
	for (const size_t count : { size_t{ 256 }, size_t{ 4096 }, size_t{ 65536 }, size_t{ 1u << 20 } }) {
		ecss::Registry<true> apart;
		ecss::Registry<true> grouped;
		grouped.registerArray<TransformMatComp, Laid>();
		std::vector<ecss::EntityId> ids;
		std::vector<Laid> whole;
		std::vector<SFE::Math::Mat4> matrices;
		std::vector<float> xs, ys, zs;
		std::mt19937 random(7);
		std::uniform_real_distribution<float> place(-1000.f, 1000.f);
		for (size_t i = 0; i < count; ++i) {
			// Its matrix set as it is, with no parent looked up (reloadTransform asks the engine's registry).
			Laid t(static_cast<ecss::SectorId>(i));
			SFE::Math::Mat4 m{ 1.f };
			m[3] = SFE::Math::Vec4(place(random), place(random), place(random), 1.f);
			t.setTransform(m);
			for (auto* registry : { &apart, &grouped }) {
				const auto id = registry->takeEntity();
				registry->addComponent<Laid>(id, t);
				registry->addComponent<TransformMatComp>(id, TransformMatComp{ t.getTransform() });
				if (registry == &apart) {
					ids.push_back(id);
				}
			}
			whole.push_back(t);
			matrices.push_back(t.getTransform());
			xs.push_back(t.getTransform()[3][0]);
			ys.push_back(t.getTransform()[3][1]);
			zs.push_back(t.getTransform()[3][2]);
		}
		volatile float sink = 0.f;
		const auto view = measure(count, [&] {
			float s = 0.f;
			for (auto [id, t] : apart.view<const Laid>()) {
				const auto& m = t->getTransform();
				s += m[3][0] + m[3][1] + m[3][2];
			}
			sink = sink + s;
		});
		// The same through the view's each(), which walks its chunks as plain arrays where it can.
		const auto viewEach = measure(count, [&] {
			float s = 0.f;
			apart.view<const Laid>().each([&](const Laid& t) {
				const auto& m = t.getTransform();
				s += m[3][0] + m[3][1] + m[3][2];
			});
			sink = sink + s;
		});
		const auto vectorWhole = measure(count, [&] {
			float s = 0.f;
			for (const auto& t : whole) {
				const auto& m = t.getTransform();
				s += m[3][0] + m[3][1] + m[3][2];
			}
			sink = sink + s;
		});
		const auto vectorMatrices = measure(count, [&] {
			float s = 0.f;
			for (const auto& m : matrices) {
				s += m[3][0] + m[3][1] + m[3][2];
			}
			sink = sink + s;
		});
		const auto fields = measure(count, [&] {
			float s = 0.f;
			for (size_t i = 0; i < xs.size(); ++i) {
				s += xs[i] + ys[i] + zs[i];
			}
			sink = sink + s;
		});
		// The render system's walk: the world matrix copied from the transform into the matrix the GPU is sent.
		const auto pairApart = measure(count, [&] {
			for (auto [id, m, t] : apart.view<TransformMatComp, const Laid>()) {
				m->mTransform = t->getTransform();
			}
		});
		const auto pairGrouped = measure(count, [&] {
			for (auto [id, m, t] : grouped.view<TransformMatComp, const Laid>()) {
				m->mTransform = t->getTransform();
			}
		});
		const auto pairGroupedEach = measure(count, [&] {
			grouped.view<TransformMatComp, const Laid>().each([](TransformMatComp& m, const Laid& t) {
				m.mTransform = t.getTransform();
			});
		});
		std::vector<SFE::Math::Mat4> sent(count);
		const auto pairVectors = measure(count, [&] {
			for (size_t i = 0; i < count; ++i) {
				sent[i] = whole[i].getTransform();
			}
		});
		std::vector<ecss::EntityId> shuffled = ids;
		std::shuffle(shuffled.begin(), shuffled.end(), random);
		const auto lookups = measure(count, [&] {
			float s = 0.f;
			for (const auto id : shuffled) {
				if (const auto t = apart.pinComponent<const Laid>(id)) {
					s += t->getTransform()[3][0];
				}
			}
			sink = sink + s;
		});
		std::printf("%8zu entities: read the position -- ecss view %.2f / %.2f, its each() %.2f / %.2f, a vector of the "
			"components %.2f / %.2f, of their matrices %.2f / %.2f, three float arrays %.2f / %.2f; copy the matrix to the "
			"GPU's -- two arrays joined %.2f / %.2f, one grouped array %.2f / %.2f, its each() %.2f / %.2f, vectors %.2f / "
			"%.2f; looked up by id, shuffled %.2f / %.2f\n",
			count, view.first, view.second, viewEach.first, viewEach.second, vectorWhole.first, vectorWhole.second,
			vectorMatrices.first, vectorMatrices.second, fields.first, fields.second, pairApart.first, pairApart.second,
			pairGrouped.first, pairGrouped.second, pairGroupedEach.first, pairGroupedEach.second, pairVectors.first,
			pairVectors.second, lookups.first, lookups.second);
	}
}
