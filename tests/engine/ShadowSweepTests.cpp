#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <random>
#include <vector>

#include "assetsModule/modelModule/BoundingVolume.h"
#include "mathModule/Forward.h"
#include "mathModule/Utils.h"
#include "renderModule/ShadowSweep.h"

// The planes that bound the view swept up-light (Render::grazedPlanes, with the view's faces turned up-light): what is
// inside them all casts a shadow into the view, what is outside one casts none there (GpuScene::cullShadowCasters).
namespace SFE::ShadowSweepTests {
	using namespace Math;

	// A camera at the origin looking down -z, 60 degrees up and down, 1.6 wide, out to 100 m.
	FrustumModule::Frustum view() {
		return FrustumModule::createFrustum(perspectiveRH_NO(radians(60.f), 1.6f, 0.5f, 100.f));
	}

	// Whether a light leaving `p` along `travel` comes into the frustum: the stretch of the way inside each face, all of
	// them at once, somewhere past p. `margin` how far clear of every face's edge the answer is, at least.
	bool reaches(const FrustumModule::Frustum& frustum, const Vec3& p, const Vec3& travel, float& margin) {
		float from = 0.f;
		float to = 1e9f;
		margin = 1e9f;
		for (const auto* face : { &frustum.leftFace, &frustum.rightFace, &frustum.bottomFace, &frustum.topFace, &frustum.nearFace, &frustum.farFace }) {
			const float at = dot(face->normal, p) + face->distance;
			const float rate = dot(face->normal, travel);
			if (std::abs(rate) < 1e-6f) {
				margin = (std::min)(margin, std::abs(at));
				if (at < 0.f) {
					return false;
				}
				continue;
			}
			const float cross = -at / rate;
			if (rate > 0.f) {
				from = (std::max)(from, cross);
			}
			else {
				to = (std::min)(to, cross);
			}
		}
		margin = (std::min)(margin, std::abs(to - from));
		return from <= to;
	}

	// Whether `p` is inside the view's faces turned up-light and the grazed planes.
	bool insideSweep(const FrustumModule::Frustum& frustum, const Vec3& p, const Vec3& travel, float& margin) {
		bool inside = true;
		margin = 1e9f;
		std::vector<FrustumModule::Plane> planes = Render::grazedPlanes(frustum, travel);
		for (const auto* face : { &frustum.leftFace, &frustum.rightFace, &frustum.bottomFace, &frustum.topFace, &frustum.nearFace, &frustum.farFace }) {
			if (dot(face->normal, travel) <= 0.f) {
				planes.push_back(*face);
			}
		}
		for (const auto& plane : planes) {
			const float at = dot(plane.normal, p) + plane.distance;
			margin = (std::min)(margin, std::abs(at));
			inside = inside && at >= 0.f;
		}
		return inside;
	}

	TEST(ShadowSweep, WhatCastsBesideTheViewIsOutside) {
		const auto frustum = view();
		const Vec3 travel = normalize(Vec3{ 1.f, -1.f, 0.f });
		float margin = 0.f;
		// Its shadow goes on away from the view, to the right of it.
		EXPECT_FALSE(insideSweep(frustum, { 60.f, 0.f, -10.f }, travel, margin));
		// Up-light of the view, its shadow falling 10 m before the eye.
		EXPECT_TRUE(insideSweep(frustum, { -20.f, 20.f, -10.f }, travel, margin));
	}

	TEST(ShadowSweep, TheSweepIsExactlyWhatReachesTheView) {
		const auto frustum = view();
		std::mt19937 random(7);
		std::uniform_real_distribution<float> across(-150.f, 150.f);
		std::uniform_real_distribution<float> turn(-1.f, 1.f);
		int checked = 0;
		for (int light = 0; light < 12; ++light) {
			// A light from above at any bearing, high or low.
			Vec3 travel{ turn(random), -0.1f - 0.9f * std::abs(turn(random)), turn(random) };
			travel = normalize(travel);
			for (int i = 0; i < 2000; ++i) {
				const Vec3 p{ across(random), across(random), across(random) };
				float clearOfReach = 0.f;
				float clearOfPlanes = 0.f;
				const bool reached = reaches(frustum, p, travel, clearOfReach);
				const bool inside = insideSweep(frustum, p, travel, clearOfPlanes);
				// Too near an edge to tell in floats: not counted.
				if (clearOfReach < 1e-2f || clearOfPlanes < 1e-2f) {
					continue;
				}
				EXPECT_EQ(inside, reached) << "light " << travel.x << ", " << travel.y << ", " << travel.z << " point " << p.x
					<< ", " << p.y << ", " << p.z;
				++checked;
			}
		}
		EXPECT_GT(checked, 20000);
	}

	TEST(ShadowSweep, EveryPlaneHoldsTheView) {
		// The light along the view: whatever edges it grazes, the view's middle is inside each plane through them.
		const auto frustum = view();
		const Vec3 travel{ 0.f, 0.f, -1.f };
		for (const auto& plane : Render::grazedPlanes(frustum, travel)) {
			EXPECT_GE(dot(plane.normal, Vec3{ 0.f, 0.f, -50.f }) + plane.distance, 0.f);
		}
	}
}
