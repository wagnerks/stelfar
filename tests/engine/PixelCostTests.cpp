#include <string>

#include <gtest/gtest.h>

#include "renderModule/PixelCost.h"
#include "rhi/RenderHardwareInterface.h"

namespace SFE::EngineTests {
	using namespace SFE::Render;

	namespace {
		const std::string kPlain =
			"#version 450 core\n"
			"layout(location = 0) out vec4 color;\n"
			"void main() {\n"
			"    color = vec4(1.0);\n"
			"}\n";

		PixelCost on(const std::string& only = {}) {
			PixelCost settings;
			settings.on = true;
			settings.only = only;
			return settings;
		}

		bool timed(const std::string& code) {
			return code.find("clock2x32ARB") != std::string::npos;
		}

		bool testedEarly(const std::string& code) {
			return code.find("layout(early_fragment_tests) in;") != std::string::npos;
		}

		// A fragment shader whose body is `body`, after `before` at the top.
		std::string shader(const std::string& body, const std::string& before = {}) {
			return "#version 450 core\n" + before + "layout(location = 0) out vec4 color;\nvoid main() {\n" + body + "}\n";
		}
	}

	TEST(PixelCost, OffLeavesTheShaderAsItIs) {
		EXPECT_EQ(instrumentPixelCost("shaders/a.fs", kPlain, PixelCost{}), kPlain);
	}

	TEST(PixelCost, TimesFragmentShadersOnly) {
		EXPECT_EQ(instrumentPixelCost("shaders/a.vs", kPlain, on()), kPlain);
		EXPECT_EQ(instrumentPixelCost("shaders/a.cs", kPlain, on()), kPlain);
		EXPECT_TRUE(timed(instrumentPixelCost("shaders/a.fs", kPlain, on())));
		// A variant's path: its defines after '?'.
		EXPECT_TRUE(timed(instrumentPixelCost("shaders/a.fs?SFE_ROUND=1", kPlain, on())));
	}

	TEST(PixelCost, ItsMainCalledBetweenTwoReadsOfTheClock) {
		const auto code = instrumentPixelCost("shaders/a.fs", kPlain, on());
		// The extension and the renaming straight after the #version line, before anything else.
		EXPECT_EQ(code.rfind("#version 450 core\n#extension GL_ARB_shader_clock : require\n#define main sfePixelCostMain\n", 0), 0u) << code;
		const auto undef = code.find("#undef main");
		ASSERT_NE(undef, std::string::npos);
		EXPECT_LT(code.find("color = vec4(1.0);"), undef);
		const auto wrapper = code.find("void main() {", undef);
		ASSERT_NE(wrapper, std::string::npos);
		EXPECT_NE(code.find("sfePixelCostMain();", wrapper), std::string::npos);
		EXPECT_NE(code.find("atomicAdd(sfePixelCost.cycles[", wrapper), std::string::npos);
		// The pass's region: set 7 on Vulkan, binding 63 on OpenGL (RenderHardwareInterface::setPixelCost).
		EXPECT_NE(code.find("set = " + std::to_string(kPixelCostSet) + ", binding = 0, std430) buffer SfePixelCost"), std::string::npos);
		EXPECT_NE(code.find("binding = " + std::to_string(kPixelCostBinding) + ", std430) buffer SfePixelCost"), std::string::npos);
		// A coarse fragment's cycles shared among the pixels it covers.
		EXPECT_NE(code.find("dFdx(gl_FragCoord.x)", wrapper), std::string::npos);
	}

	TEST(PixelCost, OnlyTheShadersAskedFor) {
		EXPECT_EQ(instrumentPixelCost("shaders/atmosphere.fs", kPlain, on("terrain")), kPlain);
		EXPECT_TRUE(timed(instrumentPixelCost("shaders/g_buffer_terrain.fs", kPlain, on("terrain"))));
	}

	TEST(PixelCost, NeverTheViewsOwn) {
		const auto view = shader("    color = vec4(0.0);\n", "// " + std::string(kPixelCostViewMark) + "\n");
		EXPECT_EQ(instrumentPixelCost("shaders/pixel_cost_view.fs", view, on()), view);
	}

	TEST(PixelCost, TestedEarlyUnlessItMayDiscardOrWritesItsDepth) {
		EXPECT_TRUE(testedEarly(instrumentPixelCost("shaders/a.fs", kPlain, on())));
		EXPECT_FALSE(testedEarly(instrumentPixelCost("shaders/a.fs", shader("    if (color.a < 0.5) discard;\n"), on())));
		EXPECT_FALSE(testedEarly(instrumentPixelCost("shaders/a.fs", shader("    gl_FragDepth = 0.5;\n"), on())));
		// Its own ask kept, not asked twice.
		const auto own = instrumentPixelCost("shaders/a.fs", shader("", "layout(early_fragment_tests) in;\n"), on());
		EXPECT_EQ(own.find("layout(early_fragment_tests) in;"), own.rfind("layout(early_fragment_tests) in;"));
	}

	TEST(PixelCost, ADiscardSwitchedOffOrOnlyMentionedIsNoDiscard) {
		// A variant without it, as g_buffer_solid.fs leaves sfe_gbuffer_surface.glsl's out.
		const auto switchedOff = shader("#ifdef SFE_CUTOUT\n    discard;\n#endif\n    color = vec4(1.0);\n");
		EXPECT_TRUE(testedEarly(instrumentPixelCost("shaders/a.fs", switchedOff, on())));
		const auto switchedOn = shader("#ifdef SFE_CUTOUT\n    discard;\n#endif\n", "#define SFE_CUTOUT\n");
		EXPECT_FALSE(testedEarly(instrumentPixelCost("shaders/a.fs", switchedOn, on())));
		const auto mentioned = shader("    // never discards, never writes gl_FragDepth\n    color = vec4(1.0);\n");
		EXPECT_TRUE(testedEarly(instrumentPixelCost("shaders/a.fs", mentioned, on())));
		const auto longerName = shader("    float discarded = 1.0;\n    color = vec4(discarded);\n");
		EXPECT_TRUE(testedEarly(instrumentPixelCost("shaders/a.fs", longerName, on())));
	}
}
