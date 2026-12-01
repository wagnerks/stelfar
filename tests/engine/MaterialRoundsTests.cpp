#include <string>
#include <vector>

#include "EngineTestFixture.h"
#include "renderModule/MaterialRounds.h"

// A G-buffer material drawn in rounds (Render::Rounds, GeometryPass): its depth laid first, then shaded round by round
// where that depth is, the stencil telling a round which pixels the rounds before it left. What the pipelines then draw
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

	TEST(MaterialRounds, EachRoundShadesWhereItsDepthIsAndStillToShadeAndAllButTheLastMarkItShaded) {
		GraphicsPipelineDesc first;
		Rounds::state(first, "shaders/x.fs?SFE_NO_WORDS&SFE_ROUND=0", { 2, true });
		EXPECT_TRUE(first.colorWrite);
		EXPECT_FALSE(first.depthStencilState.depthWrite);
		EXPECT_EQ(first.depthStencilState.depthCompareOp, CompareOp::GreaterEqual);
		EXPECT_EQ(first.depthStencilState.stencil.compareOp, CompareOp::Equal);
		EXPECT_EQ(first.depthStencilState.stencil.reference, Rounds::kToShade);
		EXPECT_EQ(first.depthStencilState.stencil.passOp, StencilOp::Zero);
		EXPECT_TRUE(first.coarseShading);

		GraphicsPipelineDesc last;
		Rounds::state(last, "shaders/x.fs?SFE_ROUND=1", { 2, false });
		EXPECT_EQ(last.depthStencilState.stencil.passOp, StencilOp::Keep);
		EXPECT_FALSE(last.depthStencilState.depthWrite);
		EXPECT_FALSE(last.coarseShading);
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
