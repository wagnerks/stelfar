#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <utility>
#include <vector>

#include "componentsModule/CascadeShadowComponent.h"
#include "mathModule/Utils.h"
#include "renderModule/renderPasses/CascadedShadowPass.h"

// Which of the sun's cascades are near, drawn every frame (CascadedShadowPass::nearCascades): every one that holds any of
// the first kNearReach metres, so what moves there (the leaves' shadows about the eye, a character's own) never steps at
// a far cascade's rate; those wholly past it are far. And which a frame draws (chooseDrawn): the far ones at their rate.
namespace SFE::CascadedShadowPassTests {
	using Render::RenderPasses::CascadedShadowPass;
	constexpr float kReach = CascadedShadowPass::kNearReach;

	TEST(CascadedShadowPass, OneEndingAtTheReachIsNear) {
		EXPECT_EQ(CascadedShadowPass::nearCascades({ 0.1f, 0.6f, 1.5f, 4.f, kReach, 40.f, 400.f }), 4u);
	}

	TEST(CascadedShadowPass, OneStraddlingTheReachIsNear) {
		EXPECT_EQ(CascadedShadowPass::nearCascades({ 0.1f, 0.6f, 1.5f, 0.5f * kReach, 2.f * kReach, 96.f, 400.f }), 4u);
	}

	TEST(CascadedShadowPass, OnesBeginningAtOrPastTheReachAreFar) {
		EXPECT_EQ(CascadedShadowPass::nearCascades({ 0.1f, kReach, 3.f * kReach, 400.f }), 1u);
		EXPECT_EQ(CascadedShadowPass::nearCascades({ 0.1f, 2.f * kReach, 400.f }), 1u);
	}

	TEST(CascadedShadowPass, AllNearWithinTheReach) {
		EXPECT_EQ(CascadedShadowPass::nearCascades({ 0.1f, 1.f, 0.5f * kReach }), 2u);
	}

	TEST(CascadedShadowPass, NoLevelsNoCascades) {
		EXPECT_EQ(CascadedShadowPass::nearCascades({}), 0u);
		EXPECT_EQ(CascadedShadowPass::nearCascades({ 0.1f }), 0u);
	}

	// Which cascades a frame draws (CascadedShadowPass::chooseDrawn), frame after frame: each one's age goes on by the
	// frame's step and back to nothing when it is drawn. How many times each was drawn over `frames`.
	std::vector<int> drawsOver(int frames, size_t cascades, size_t firstFar, float rate, float step,
		std::vector<int>* mostAFrame = nullptr) {
		std::vector<CascadedShadowPass::Timing> timing(cascades);
		std::vector<int> draws(cascades, 0);
		float budget = 0.f;
		for (int frame = 0; frame < frames; ++frame) {
			for (auto& one : timing) {
				one.age += step;
			}
			const auto drawn = CascadedShadowPass::chooseDrawn(timing, firstFar, rate, step, budget);
			int far = 0;
			for (size_t layer = 0; layer < cascades; ++layer) {
				if (drawn[layer]) {
					++draws[layer];
					timing[layer].age = 0.f;
					far += layer >= firstFar ? 1 : 0;
				}
			}
			if (mostAFrame) {
				mostAFrame->push_back(far);
			}
		}
		return draws;
	}

	// The game's six: four near, two far at a half and a third of 30 a second, a minute at 60 frames a second with the
	// camera standing still. The near ones took the far ones' turns, and those came only when the camera had gone a
	// quarter of their width: never, standing.
	TEST(CascadedShadowPass, StandingStillTheFarOnesComeAtTheirRate) {
		const auto draws = drawsOver(3600, 6, 4, 30.f, 1.f / 60.f);
		for (size_t layer = 0; layer < 4; ++layer) {
			EXPECT_EQ(draws[layer], 3600) << "near cascade " << layer;
		}
		EXPECT_NEAR(draws[4], 15 * 60, 60) << "the first far one, half the rate";
		EXPECT_NEAR(draws[5], 10 * 60, 60) << "the second, a third";
	}

	// However the frames come, slow or fast, the far ones keep to their rates, as near as whole frames come to them: one
	// due every 1/15 s at 20 frames a second is drawn every second frame.
	TEST(CascadedShadowPass, TheFarOnesRateHoldsAtAnyFrameRate) {
		for (const float fps : { 20.f, 30.f, 144.f }) {
			const int frames = static_cast<int>(fps * 60.f);
			const auto draws = drawsOver(frames, 6, 4, 30.f, 1.f / fps);
			for (const auto& [layer, perSecond] : { std::pair{ size_t{ 4 }, 15.f }, std::pair{ size_t{ 5 }, 10.f } }) {
				const float expected = fps / std::ceil(fps / perSecond - 1e-3f) * 60.f;
				EXPECT_NEAR(draws[layer], expected, 0.05f * expected) << "far cascade " << layer << ", " << fps << " frames a second";
			}
		}
	}

	// Their cost spread over the frames: at 60 frames a second and 25 far draws a second, no more than the two turns a
	// frame may save up for one, and two in a frame only now and then, where both come due together.
	TEST(CascadedShadowPass, TheFarOnesAreSpreadOverTheFrames) {
		std::vector<int> farAFrame;
		drawsOver(600, 6, 4, 30.f, 1.f / 60.f, &farAFrame);
		EXPECT_LE(*std::max_element(farAFrame.begin(), farAFrame.end()), 2);
		EXPECT_LT(std::count(farAFrame.begin(), farAFrame.end(), 2), 600 / 10);
	}

	// One that must be drawn (never drawn yet, the camera gone from where it was) is drawn at once, turns or none.
	TEST(CascadedShadowPass, OneThatMustBeIsDrawnAtOnce) {
		std::vector<CascadedShadowPass::Timing> timing(6);
		timing[5].must = true;
		float budget = 0.f;
		const auto drawn = CascadedShadowPass::chooseDrawn(timing, 4, 30.f, 1.f / 60.f, budget);
		EXPECT_TRUE(drawn[5]);
		EXPECT_FALSE(drawn[4]);
		EXPECT_LT(budget, 0.f) << "paid back over the next frames";
	}

	// No rate: every cascade every frame.
	TEST(CascadedShadowPass, NoRateDrawsEveryFrame) {
		const auto draws = drawsOver(100, 6, 4, 0.f, 1.f / 60.f);
		for (const int count : draws) {
			EXPECT_EQ(count, 100);
		}
	}

	// Which cascades hold only what stands near them (CascadedShadowPass::firstWhole): those before the first whole one,
	// which draws the widest penumbra whole. Cascades with a texel and a near pad each, metres.
	std::vector<ComponentsModule::ShadowCascade> cascadesOf(const std::vector<std::pair<float, float>>& texelAndPad) {
		std::vector<ComponentsModule::ShadowCascade> cascades(texelAndPad.size());
		for (size_t i = 0; i < cascades.size(); ++i) {
			cascades[i].worldPerTexel = texelAndPad[i].first;
			cascades[i].nearPad = texelAndPad[i].second;
		}
		return cascades;
	}
	// The game's: a 2048 map round the hands, the first 1.5 m, 6 m and 24 m; a penumbra 3 cm at most, the sun's width
	// 5 cm a metre, the least filter 2.5 texels.
	const auto kGame = cascadesOf({ { 0.0012f, 3.3f }, { 0.002f, 3.f }, { 0.006f, 9.f }, { 0.023f, 30.f }, { 0.09f, 100.f },
		{ 0.4f, 400.f } });
	constexpr float kLeast = 2.5f;
	constexpr float kSunWidth = 0.05f;
	constexpr float kWidest = 0.03f;

	TEST(CascadedShadowPass, TheFirstWholeIsTheLastThatDrawsTheWidestPenumbra) {
		// The 6 m one draws 3 cm whole (2.5 texels of 6 mm); the 24 m one's least is 6 cm.
		EXPECT_EQ(CascadedShadowPass::firstWhole(kGame, 4, kLeast, kSunWidth, kWidest), 2u);
		// A wider penumbra: the 24 m one draws it too.
		EXPECT_EQ(CascadedShadowPass::firstWhole(kGame, 4, kLeast, kSunWidth, 0.06f), 3u);
	}

	TEST(CascadedShadowPass, TheFirstWholeIsDrawnEveryFrame) {
		// The 24 m one would do for a wider penumbra, but it is far (drawn at a rate), so the 6 m one holds everything.
		EXPECT_EQ(CascadedShadowPass::firstWhole(kGame, 3, kLeast, kSunWidth, 0.06f), 2u);
		EXPECT_EQ(CascadedShadowPass::firstWhole(kGame, 1, kLeast, kSunWidth, kWidest), 0u);
	}

	TEST(CascadedShadowPass, ANearPadShorterThanTheWidestPenumbraNeedsHoldsEverything) {
		// Past 0.3 m a shadow is not yet as soft as it gets at a sun 5 cm a metre wide: the 1.5 m one holds all of it.
		auto cascades = kGame;
		cascades[1].nearPad = 0.3f;
		EXPECT_EQ(CascadedShadowPass::firstWhole(cascades, 4, kLeast, kSunWidth, kWidest), 1u);
	}

	TEST(CascadedShadowPass, NoPenumbraOrNoSunWidthEveryCascadeIsWhole) {
		EXPECT_EQ(CascadedShadowPass::firstWhole(kGame, 4, kLeast, kSunWidth, 0.f), 0u);
		EXPECT_EQ(CascadedShadowPass::firstWhole(kGame, 4, kLeast, 0.f, kWidest), 0u);
		EXPECT_EQ(CascadedShadowPass::firstWhole({}, 4, kLeast, kSunWidth, kWidest), 0u);
	}

	// The box a cascade's map takes of the world along the light (CascadeShadowComponent::getLightSpaceMatrix): the slice
	// whole between its planes, `pad` of it up-light before the near one and as much ground behind it as the circle is
	// wide -- whichever way the slice lies along the light, and however small it is.
	TEST(CascadedShadowPass, ASliceLiesWholeBetweenItsMapsPlanes) {
		using ComponentsModule::CascadeShadowComponent;
		for (const float reach : { 0.6f, 6.f, 96.f }) {
			for (const float towards : { 1.f, -1.f }) { // the view looks down the light, and into it
				// The light travels down -Z of its view; the eye a metre up-light of the slice's middle, as the pass puts it.
				std::vector<Math::Vec4> corners;
				for (const float along : { 0.1f, reach }) {
					for (const float x : { -along, along }) {
						for (const float y : { -along, along }) {
							corners.emplace_back(x, y, towards * -along, 1.f);
						}
					}
				}
				const float middle = towards * -0.5f * (0.1f + reach);
				Math::Mat4 view(1);
				view[3][2] = -middle - 1.f;
				float range = 0.f;
				const auto lightSpace = CascadeShadowComponent::getLightSpaceMatrix(corners, view, 1.5f, 1.5f, 2048.f, nullptr, &range);
				float nearest = 1.f;
				float farthest = 0.f;
				for (const auto& corner : corners) {
					const float depth = (lightSpace * corner).z * 0.5f + 0.5f;
					nearest = (std::min)(nearest, depth);
					farthest = (std::max)(farthest, depth);
				}
				const float deep = (std::max)(reach - 0.1f, 1.f);
				EXPECT_NEAR(nearest * range, 1.5f * deep, 0.01f * deep) << reach << " " << towards;
				EXPECT_GE((1.f - farthest) * range, 2.f * reach) << reach << " " << towards;
			}
		}
	}

	// Whether a map kept from a frame before still stands for its slice (CascadedShadowPass::mapStands).
	Math::Mat4 mapRound(const float x, const float y, const float half, const float turned = 0.f) {
		const float c = std::cos(turned);
		const float s = std::sin(turned);
		Math::Mat4 view(1); // the light turned about its map's x
		view[1][1] = c;
		view[2][1] = -s;
		view[1][2] = s;
		view[2][2] = c;
		return Math::orthoRH_NO(x - half, x + half, y - half, y + half, -100.f, 100.f) * view;
	}

	TEST(CascadedShadowPass, AMapStandsWhileItsSliceIsWholeInIt) {
		const auto kept = mapRound(500.f, -300.f, 100.f);
		EXPECT_TRUE(CascadedShadowPass::mapStands(kept, kept));
		EXPECT_TRUE(CascadedShadowPass::mapStands(kept, mapRound(508.f, -292.f, 100.f)));
		// The view turned: the slice's middle swings round the eye, the eye where it was.
		EXPECT_FALSE(CascadedShadowPass::mapStands(kept, mapRound(516.f, -300.f, 100.f)));
		EXPECT_FALSE(CascadedShadowPass::mapStands(kept, mapRound(500.f, -285.f, 100.f)));
	}

	TEST(CascadedShadowPass, AMapOfAnotherLightDoesNotStand) {
		const auto kept = mapRound(0.f, 0.f, 100.f);
		EXPECT_TRUE(CascadedShadowPass::mapStands(kept, mapRound(0.f, 0.f, 100.f, 0.002f)));
		EXPECT_FALSE(CascadedShadowPass::mapStands(kept, mapRound(0.f, 0.f, 100.f, 0.05f)));
	}
}
