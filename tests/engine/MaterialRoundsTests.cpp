#include <string>
#include <vector>

#include "EngineTestFixture.h"
#include "renderModule/MaterialRounds.h"

// A G-buffer material drawn in rounds (Render::Rounds, GeometryPass): its depth laid first, then shaded round by round
// where that depth is, each round's shader taking its own pixels and discarding the rest. What the pipelines then draw
// is seen in the game (the ground's shots, the same as before to the tile).
namespace SFE::EngineTests {
	using namespace Render;

	TEST(MaterialRounds, AShaderSaysItsRoundsAndThatItMayShadeCoarselyAtALinesStart) {
		const auto both = Rounds::declaredIn("#version 450 core\n#define SFE_ROUNDS 2\n  #define SFE_COARSE_SHADING\r\nvoid main() {}\n");
		EXPECT_EQ(both.rounds, 2u);
		EXPECT_TRUE(both.coarse);
		const auto none = Rounds::declaredIn("#version 450 core\n// #define SFE_ROUNDS 3\nx #define SFE_COARSE_SHADING\n"
			"#define SFE_COARSE_SHADING_NOT\nvoid main() {}\n");
		EXPECT_EQ(none.rounds, 1u);
		EXPECT_FALSE(none.coarse);
	}

	TEST(MaterialRounds, OneRoundIsTheShaderItselfAndMoreAreTheDepthRoundThenEachAfterItsVariant) {
		EXPECT_EQ(Rounds::shaders("shaders/x.fs", 1), (std::vector<std::string>{ "shaders/x.fs" }));
		EXPECT_EQ(Rounds::shaders("shaders/x.fs?SFE_NO_WORDS", 2), (std::vector<std::string>{
			"shaders/x.fs?SFE_NO_WORDS&SFE_DEPTH_ROUND", "shaders/x.fs?SFE_NO_WORDS&SFE_ROUND=0", "shaders/x.fs?SFE_NO_WORDS&SFE_ROUND=1" }));
		EXPECT_EQ(Rounds::shaders("shaders/x.fs", 2).front(), "shaders/x.fs?SFE_DEPTH_ROUND");
	}

	TEST(MaterialRounds, TheDepthRoundLaysTheDepthAloneAndMarksEachPixelToBeShaded) {
		GraphicsPipelineDesc desc;
		Rounds::state(desc, "shaders/x.fs?SFE_DEPTH_ROUND", { 2, true });
		EXPECT_FALSE(desc.colorWrite);
		EXPECT_TRUE(desc.depthStencilState.depthWrite);
		EXPECT_EQ(desc.depthStencilState.depthCompareOp, CompareOp::Greater);
		EXPECT_TRUE(desc.depthStencilState.stencil.enabled);
		EXPECT_EQ(desc.depthStencilState.stencil.compareOp, CompareOp::Always);
		EXPECT_EQ(desc.depthStencilState.stencil.passOp, StencilOp::Replace);
		EXPECT_EQ(desc.depthStencilState.stencil.reference, Rounds::kToShade);
		// It writes depth: never a block of pixels at once.
		EXPECT_FALSE(desc.coarseShading);
	}

	// None marks what it shades: a mark is made at the test, before the shader could discard the pixel, so a round that
	// marked would have to test after it shades, and shade every pixel hidden under what was drawn over its depth.
	TEST(MaterialRounds, EachRoundShadesWhereItsDepthIsAndMarksNothing) {
		GraphicsPipelineDesc first;
		Rounds::state(first, "shaders/x.fs?SFE_NO_WORDS&SFE_ROUND=0", { 2, true });
		EXPECT_TRUE(first.colorWrite);
		EXPECT_FALSE(first.depthStencilState.depthWrite);
		EXPECT_EQ(first.depthStencilState.depthCompareOp, CompareOp::GreaterEqual);
		EXPECT_EQ(first.depthStencilState.stencil.compareOp, CompareOp::Equal);
		EXPECT_EQ(first.depthStencilState.stencil.reference, Rounds::kToShade);
		EXPECT_EQ(first.depthStencilState.stencil.compareMask, 0x0F);
		EXPECT_EQ(first.depthStencilState.stencil.passOp, StencilOp::Keep);
		EXPECT_EQ(first.depthStencilState.stencil.writeMask, 0);
		EXPECT_TRUE(first.coarseShading);

		GraphicsPipelineDesc last;
		Rounds::state(last, "shaders/x.fs?SFE_ROUND=1", { 2, false });
		EXPECT_EQ(last.depthStencilState.stencil.reference, 0x03) << "the depth round's bit and its own";
		EXPECT_EQ(last.depthStencilState.stencil.passOp, StencilOp::Keep);
		EXPECT_FALSE(last.depthStencilState.depthWrite);
		EXPECT_FALSE(last.coarseShading);
	}

	// Before each round but the first, the pixels the one before left it are put in the stencil (its bit set over the
	// round before's), by a program over the whole picture that writes nothing else.
	TEST(MaterialRounds, WhatARoundLeftTheNextIsPutInTheStencilBeforeIt) {
		EXPECT_EQ(Rounds::stencilOf(0), Rounds::kToShade);
		EXPECT_EQ(Rounds::leftShader(2), "shaders/rounds_left.fs?SFE_ROUND=2");
		GraphicsPipelineDesc second;
		Rounds::leftState(second, 2);
		EXPECT_FALSE(second.colorWrite);
		EXPECT_FALSE(second.depthStencilState.depthTest);
		EXPECT_FALSE(second.depthStencilState.depthWrite);
		const auto& stencil = second.depthStencilState.stencil;
		EXPECT_TRUE(stencil.enabled);
		EXPECT_EQ(stencil.compareOp, CompareOp::Equal);
		EXPECT_EQ(stencil.reference & stencil.compareMask, 0x03) << "where round 1 was to shade";
		EXPECT_EQ(stencil.passOp, StencilOp::Replace);
		EXPECT_EQ(stencil.writeMask, 0x04);
		EXPECT_EQ(stencil.reference & 0x0F, Rounds::stencilOf(2)) << "what round 2 then finds";
	}

	// What a round leaves the next (sfe_rounds.glsl): a bit a pixel, a plane of them a round but the last, 32 pixels a
	// word; a shader that says more rounds than kMostRounds is drawn in that many.
	// A word a pixel, not a bit: a plain store needs no atomic, which Direct3D 11's shader model 5.0 refuses before the
	// gradients a round's material reads after it (FXC X3662).
	TEST(MaterialRounds, EachRoundButTheLastLeavesTheNextAWordAPixel) {
		EXPECT_EQ(Rounds::leftWords(3840, 2160, 1), 0u);
		EXPECT_EQ(Rounds::leftWords(3840, 2160, 2), 3840u * 2160u);
		EXPECT_EQ(Rounds::leftWords(5, 7, 3), 2u * 35u) << "35 pixels: a plane of 35 words a round but the last";
		EXPECT_EQ(Rounds::leftWords(1, 1, 9), Rounds::kMostRounds - 1);
		EXPECT_EQ(Rounds::declaredIn("#define SFE_ROUNDS 9\nvoid main() {}\n").rounds, Rounds::kMostRounds);
	}

	TEST(MaterialRounds, AShaderOfOneRoundIsDrawnAsItIsAndShadesCoarselyWhereItSaysSo) {
		GraphicsPipelineDesc coarse;
		coarse.depthStencilState.depthCompareOp = CompareOp::Greater;
		Rounds::state(coarse, "shaders/x.fs?SFE_NO_WORDS", { 1, true });
		EXPECT_TRUE(coarse.coarseShading);
		EXPECT_TRUE(coarse.colorWrite);
		EXPECT_TRUE(coarse.depthStencilState.depthWrite);
		EXPECT_EQ(coarse.depthStencilState.depthCompareOp, CompareOp::Greater);
		EXPECT_FALSE(coarse.depthStencilState.stencil.enabled);

		GraphicsPipelineDesc fine;
		Rounds::state(fine, "shaders/x.fs", { 1, false });
		EXPECT_FALSE(fine.coarseShading);
	}

	TEST(MaterialRounds, APipelineOfNoRoundIsLeftAsItIs) {
		GraphicsPipelineDesc desc;
		desc.depthStencilState.depthCompareOp = CompareOp::Greater;
		Rounds::state(desc, "shaders/x.fs?SFE_ROUNDED=1&SFE_DEPTH_ROUNDS", { 2, true });
		EXPECT_TRUE(desc.colorWrite);
		EXPECT_TRUE(desc.depthStencilState.depthWrite);
		EXPECT_EQ(desc.depthStencilState.depthCompareOp, CompareOp::Greater);
		EXPECT_FALSE(desc.depthStencilState.stencil.enabled);
		EXPECT_FALSE(desc.coarseShading);
	}
}
