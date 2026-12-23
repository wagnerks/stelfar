#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <numeric>
#include <random>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <Jolt/Jolt.h>
#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Body/BodyInterface.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/ConvexHullShape.h>

#include "mathModule/PortableMath.h"
#include "mathModule/PortableRandom.h"
#include "multithreading/JoltJobs.h"
#include "systemsModule/PhysicsLayers.h"
#include "systemsModule/systems/PhysicsSystem.h"

// What two machines work out apart and must agree on to the bit (Math::Portable, and Jolt built for it). The goldens are what
// these came to on Windows and on Linux alike: one that moves on one system alone is that system's library or compiler let in
// somewhere, and one that moves on both changes the worlds laid by it.
namespace SFE::EngineTests {
	namespace {
		namespace P = Math::Portable;

		// Everything it is given, bit by bit.
		struct Sum {
			uint64_t sum = 1469598103934665603ull;
			template<class T>
			void add(const T value) {
				std::array<unsigned char, sizeof(T)> bytes;
				std::memcpy(bytes.data(), &value, sizeof(T));
				for (const auto byte : bytes) {
					sum = (sum ^ byte) * 1099511628211ull;
				}
			}
			std::string text() const {
				char hex[20];
				std::snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(sum));
				return hex;
			}
		};

		// How many floats apart they are.
		int64_t apart(const float a, const float b) {
			if (std::isnan(a) || std::isnan(b)) {
				return std::isnan(a) && std::isnan(b) ? 0 : std::numeric_limits<int64_t>::max();
			}
			const auto place = [](const float v) {
				const auto bits = std::bit_cast<int32_t>(v);
				return bits < 0 ? -static_cast<int64_t>(bits & 0x7FFFFFFF) : static_cast<int64_t>(bits);
			};
			return std::abs(place(a) - place(b));
		}

		// `ours` over `low` to `high`: the bits it comes to, and within a float of what the same worked out in double by the
		// system's library rounds to.
		template<class Ours, class Theirs>
		std::string over(const char* name, const double low, const double high, const Ours& ours, const Theirs& theirs) {
			std::mt19937 random(11);
			Sum sum;
			int64_t worst = 0;
			int off = 0;
			constexpr int kMany = 200000;
			for (int i = 0; i < kMany; ++i) {
				const double x = low + (high - low) * (static_cast<double>(random()) / 4294967296.0);
				const auto single = static_cast<float>(x);
				const float got = ours(single);
				sum.add(got);
				sum.add(ours(x));
				const auto away = apart(got, static_cast<float>(theirs(static_cast<double>(single))));
				worst = (std::max)(worst, away);
				off += away != 0;
			}
			EXPECT_LE(worst, 1) << name;
			EXPECT_LE(off, 2) << name << ": not the nearest float";
			return sum.text();
		}
	}

	TEST(Portable, MathIsTheSameToTheBitOnEverySystem) {
#define OVER(name, low, high) over(#name, low, high, [](const auto x) { return P::name(x); }, [](const double x) { return std::name(x); })
		EXPECT_EQ(OVER(sin, -40., 40.), "da9648b5c16f40d2");
		EXPECT_EQ(OVER(sin, -9e5, 9e5), "ebb12ba000e6694a");
		EXPECT_EQ(OVER(cos, -40., 40.), "adbccfe8f7411a41");
		EXPECT_EQ(OVER(tan, -1.5, 1.5), "c957a4fc828fa678");
		EXPECT_EQ(OVER(atan, -20., 20.), "d5a1dd1b965b34e2");
		EXPECT_EQ(OVER(asin, -1., 1.), "5651a45391be84d2");
		EXPECT_EQ(OVER(acos, -1., 1.), "362c6422129eecff");
		EXPECT_EQ(OVER(exp, -80., 80.), "f2d6c8b6ca6ba7ca");
		EXPECT_EQ(OVER(log, 1e-9, 3.), "9bd520dab48d8151");
		EXPECT_EQ(OVER(log, 1., 1e9), "84c9c94ee55c7839");
#undef OVER
		std::mt19937 random(5);
		Sum sum;
		int off = 0;
		for (int i = 0; i < 200000; ++i) {
			const float a = P::between(random, 1e-3f, 300.f);
			const float b = P::between(random, -3.f, 3.f);
			const float c = P::between(random, -40.f, 40.f);
			const float power = P::pow(a, b);
			const float angle = P::atan2(c, b);
			const float length = P::hypot(c, b);
			off += apart(power, static_cast<float>(std::pow(static_cast<double>(a), static_cast<double>(b)))) != 0;
			off += apart(angle, static_cast<float>(std::atan2(static_cast<double>(c), static_cast<double>(b)))) != 0;
			off += apart(length, static_cast<float>(std::sqrt(static_cast<double>(c) * c + static_cast<double>(b) * b))) != 0;
			for (const float value : { power, angle, length, P::hypot(a, b, c), P::lerp(a, c, b * 0.3f), P::lerp(a, a + c, b) }) {
				sum.add(value);
			}
		}
		EXPECT_LE(off, 2);
		EXPECT_EQ(sum.text(), "885515b76976a5fb");
	}

	TEST(Portable, MathAtTheEdgesIsTheLibrarys) {
		constexpr float kInf = std::numeric_limits<float>::infinity();
		EXPECT_EQ(P::exp(1000.f), kInf);
		EXPECT_EQ(P::exp(-1000.f), 0.f);
		EXPECT_EQ(P::exp(0.f), 1.f);
		EXPECT_EQ(P::log(0.f), -kInf);
		EXPECT_EQ(P::log(1.f), 0.f);
		EXPECT_TRUE(std::isnan(P::log(-1.f)));
		EXPECT_EQ(P::pow(-2.f, 3.f), -8.f);
		EXPECT_EQ(P::pow(-2.f, 2.f), 4.f);
		EXPECT_TRUE(std::isnan(P::pow(-2.f, 0.5f)));
		EXPECT_EQ(P::pow(0.f, 2.f), 0.f);
		EXPECT_EQ(P::pow(0.f, -1.f), kInf);
		EXPECT_EQ(P::pow(5.f, 0.f), 1.f);
		for (const float y : { -1.f, -0.f, 0.f, 1.f, kInf, -kInf }) {
			for (const float x : { -1.f, -0.f, 0.f, 1.f, kInf, -kInf }) {
				EXPECT_LE(apart(P::atan2(y, x), std::atan2(y, x)), 1) << y << ", " << x;
				EXPECT_EQ(std::signbit(P::atan2(y, x)), std::signbit(std::atan2(y, x))) << y << ", " << x;
			}
		}
		EXPECT_EQ(P::sin(0.f), 0.f);
		EXPECT_EQ(P::cos(0.f), 1.f);
		EXPECT_EQ(P::acos(1.f), 0.f);
		EXPECT_FLOAT_EQ(P::asin(-1.f), -1.57079633f);
		EXPECT_EQ(P::lerp(3.f, 7.f, 0.f), 3.f);
		EXPECT_EQ(P::lerp(3.f, 7.f, 1.f), 7.f);
		EXPECT_NEAR(P::sin(1e9), std::sin(1e9), 1e-6);
	}

	// A float's way (Quick) and a double's (Detail) are two: over every size a float has, each comes to the same number, and
	// where one takes over from the other nothing jumps.
	TEST(Portable, AFloatIsWorkedOutAsItsDoubleIs) {
		const auto same = [](const char* name, const auto& of, const float x) {
			const float got = of(x);
			const auto nearest = static_cast<float>(of(static_cast<double>(x)));
			EXPECT_LE(apart(got, nearest), 1) << name << " of " << x;
			return got != nearest && !(std::isnan(got) && std::isnan(nearest));
		};
		int off = 0;
		const auto all = [&](const float x) {
			off += same("sin", [](const auto v) { return P::sin(v); }, x);
			off += same("cos", [](const auto v) { return P::cos(v); }, x);
			off += same("tan", [](const auto v) { return P::tan(v); }, x);
			off += same("asin", [](const auto v) { return P::asin(v); }, x);
			off += same("acos", [](const auto v) { return P::acos(v); }, x);
			off += same("atan", [](const auto v) { return P::atan(v); }, x);
			off += same("exp", [](const auto v) { return P::exp(v); }, x);
			off += same("log", [](const auto v) { return P::log(v); }, x);
			const auto [sine, cosine] = P::sinCos(x);
			EXPECT_EQ(apart(sine, P::sin(x)), 0) << x;
			EXPECT_EQ(apart(cosine, P::cos(x)), 0) << x;
		};
		for (uint64_t bits = 0; bits < (1ull << 32); bits += 9973) {
			all(std::bit_cast<float>(static_cast<uint32_t>(bits)));
		}
		for (const float edge : { 0.785398f, 0.78539816f, 0.5f, 1.f, 1.5707964f, 3.1415927f, 1e6f, 110.f, 88.72284f, 103.97208f, 0.6953125f, 1.17549435e-38f }) {
			float below = edge;
			float above = edge;
			for (int i = 0; i < 40; ++i) {
				for (const float x : { below, above, -below, -above }) {
					all(x);
				}
				below = std::nextafter(below, 0.f);
				above = std::nextafter(above, std::numeric_limits<float>::infinity());
			}
		}
		EXPECT_LE(off, 2) << "not the nearest float";
	}

	TEST(Portable, DrawsAreTheSameOnEverySystem) {
		std::mt19937 random(3);
		Sum sum;
		double mean = 0.;
		for (int i = 0; i < 50000; ++i) {
			const float drawn = P::unit(random);
			ASSERT_GE(drawn, 0.f);
			ASSERT_LT(drawn, 1.f);
			mean += drawn / 50000.;
			sum.add(drawn);
			sum.add(P::between(random, -2.f, 7.f));
		}
		EXPECT_NEAR(mean, 0.5, 0.01);
		std::array<int, 6> times{};
		for (int i = 0; i < 60000; ++i) {
			const int drawn = P::whole(random, -2, 3);
			ASSERT_GE(drawn, -2);
			ASSERT_LE(drawn, 3);
			++times[static_cast<size_t>(drawn + 2)];
			sum.add(drawn);
		}
		for (const int each : times) {
			EXPECT_NEAR(each, 10000, 500);
		}
		EXPECT_EQ(P::whole(random, 4, 4), 4);
		std::vector<int> cards(52);
		std::iota(cards.begin(), cards.end(), 0);
		for (int i = 0; i < 100; ++i) {
			P::shuffle(cards.begin(), cards.end(), random);
			for (const int card : cards) {
				sum.add(card);
			}
		}
		std::sort(cards.begin(), cards.end());
		for (int i = 0; i < 52; ++i) {
			EXPECT_EQ(cards[static_cast<size_t>(i)], i);
		}
		const std::vector<float> weights{ 1.f, 3.f, 0.f, 6.f };
		const P::Weighted weighted(weights.begin(), weights.end());
		std::array<int, 4> of{};
		for (int i = 0; i < 100000; ++i) {
			const size_t one = weighted(random);
			ASSERT_LT(one, of.size());
			++of[one];
			sum.add(static_cast<uint64_t>(one));
		}
		EXPECT_NEAR(of[0], 10000, 500);
		EXPECT_NEAR(of[1], 30000, 700);
		EXPECT_EQ(of[2], 0);
		EXPECT_NEAR(of[3], 60000, 700);
		EXPECT_EQ(sum.text(), "1aeba3cf7189a1fa");
	}

	// A heap let fall: hundreds of contacts solved on many threads, and every thing in it comes to lie in the same place to the
	// bit on every system.
	TEST(Portable, AHeapComesToRestTheSameOnEverySystem) {
		SystemsModule::PhysicsSystem made;
		auto& world = made.world();
		auto& bodies = world.GetBodyInterface();
		namespace Layers = SystemsModule::PhysicsLayers;
		// A pit: a floor and four walls.
		std::vector<JPH::BodyID> pit;
		const auto stand = [&](const JPH::Vec3 half, const JPH::RVec3 at) {
			pit.push_back(bodies.CreateAndAddBody(JPH::BodyCreationSettings(new JPH::BoxShape(half), at, JPH::Quat::sIdentity(), JPH::EMotionType::Static, Layers::kStatic),
				JPH::EActivation::DontActivate));
		};
		stand(JPH::Vec3(4.f, 1.f, 4.f), JPH::RVec3(0.f, -1.f, 0.f));
		stand(JPH::Vec3(1.f, 15.f, 4.f), JPH::RVec3(1.9f, 15.f, 0.f));
		stand(JPH::Vec3(1.f, 15.f, 4.f), JPH::RVec3(-1.9f, 15.f, 0.f));
		stand(JPH::Vec3(4.f, 15.f, 1.f), JPH::RVec3(0.f, 15.f, 1.9f));
		stand(JPH::Vec3(4.f, 15.f, 1.f), JPH::RVec3(0.f, 15.f, -1.9f));
		std::mt19937 random(17);
		std::vector<JPH::BodyID> heap;
		for (int i = 0; i < 160; ++i) {
			JPH::ShapeRefC shape;
			if (i % 2 == 0) {
				const float x = P::between(random, 0.08f, 0.3f);
				const float y = P::between(random, 0.05f, 0.2f);
				shape = new JPH::BoxShape(JPH::Vec3(x, y, 0.15f), 0.01f);
			}
			else {
				JPH::Array<JPH::Vec3> points;
				for (int k = 0; k < 12; ++k) {
					const float x = P::between(random, -0.25f, 0.25f);
					const float y = P::between(random, -0.15f, 0.15f);
					const float z = P::between(random, -0.2f, 0.2f);
					points.push_back(JPH::Vec3(x, y, z));
				}
				const auto hull = JPH::ConvexHullShapeSettings(points, 0.01f).Create();
				ASSERT_FALSE(hull.HasError()) << hull.GetError().c_str();
				shape = hull.Get();
			}
			const float x = P::between(random, -0.5f, 0.5f);
			const float z = P::between(random, -0.5f, 0.5f);
			const float turn = P::between(random, 0.f, 6.f);
			const JPH::Quat turned = JPH::Quat::sRotation(JPH::Vec3(1.f, static_cast<float>(i % 5), 2.f).Normalized(), turn);
			heap.push_back(bodies.CreateAndAddBody(JPH::BodyCreationSettings(shape, JPH::RVec3(x, 0.4f + 0.12f * static_cast<float>(i), z), turned,
				JPH::EMotionType::Dynamic, Layers::kMoving), JPH::EActivation::Activate));
		}
		world.OptimizeBroadPhase();
		JPH::TempAllocatorMalloc temp;
		Tasks::JoltJobs jobs(JPH::cMaxPhysicsJobs, JPH::cMaxPhysicsBarriers);
		for (int step = 0; step < 300; ++step) {
			world.Update(1.f / 60.f, 1, &temp, &jobs);
		}
		Sum sum;
		float highest = 0.f;
		for (const auto id : heap) {
			JPH::RVec3 at;
			JPH::Quat turn;
			bodies.GetPositionAndRotation(id, at, turn);
			for (const float value : { static_cast<float>(at.GetX()), static_cast<float>(at.GetY()), static_cast<float>(at.GetZ()), turn.GetX(), turn.GetY(), turn.GetZ(), turn.GetW() }) {
				sum.add(value);
			}
			highest = (std::max)(highest, static_cast<float>(at.GetY()));
		}
		// It fell into a heap: neither one layer nor still in the air.
		EXPECT_GT(highest, 0.8f);
		EXPECT_LT(highest, 4.f);
		EXPECT_EQ(sum.text(), "5a318623ee69ac33");
		bodies.RemoveBodies(heap.data(), static_cast<int>(heap.size()));
		bodies.DestroyBodies(heap.data(), static_cast<int>(heap.size()));
		bodies.RemoveBodies(pit.data(), static_cast<int>(pit.size()));
		bodies.DestroyBodies(pit.data(), static_cast<int>(pit.size()));
	}
}
