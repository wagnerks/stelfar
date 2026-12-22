#include "PixelCost.h"

#include <cctype>
#include <mutex>

#include "core/Engine.h"
#include "rhi/RenderHardwareInterface.h"
#include "rhi/SpirvCompiler.h"

namespace SFE::Render {
	namespace {
		std::mutex gMutex;
		PixelCost gNow;
		PixelCost gAsked;
		bool gPending = false;

		// Where a line is put after the #version line (at the top of a text without one), as ShaderBase puts a variant's
		// defines.
		size_t afterVersion(const std::string& code) {
			for (size_t line = 0; line < code.size();) {
				const auto end = code.find('\n', line);
				const auto first = code.find_first_not_of(" \t", line);
				if (first != std::string::npos && code.compare(first, 8, "#version") == 0) {
					return end == std::string::npos ? code.size() : end + 1;
				}
				if (end == std::string::npos) {
					break;
				}
				line = end + 1;
			}
			return 0;
		}

		// Whether `word` is in `text` as a word of its own, not part of a longer name.
		bool hasWord(const std::string& text, const std::string_view word) {
			const auto isName = [](const char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; };
			for (auto at = text.find(word); at != std::string::npos; at = text.find(word, at + 1)) {
				const auto end = at + word.size();
				if ((at == 0 || !isName(text[at - 1])) && (end >= text.size() || !isName(text[end]))) {
					return true;
				}
			}
			return false;
		}
	}

	PixelCost pixelCost() {
		std::lock_guard lock(gMutex);
		return gNow;
	}

	PixelCost pixelCostWanted() {
		std::lock_guard lock(gMutex);
		return gPending ? gAsked : gNow;
	}

	bool pixelCostBusy() {
		std::lock_guard lock(gMutex);
		return gNow.on || gPending;
	}

	void askPixelCost(const PixelCost& wanted) {
		std::lock_guard lock(gMutex);
		gAsked = wanted;
		gPending = true;
	}

	bool takePixelCostAsked(bool& retime) {
		std::lock_guard lock(gMutex);
		retime = false;
		if (!gPending) {
			return false;
		}
		gPending = false;
		retime = gAsked.on != gNow.on || (gAsked.on && gAsked.only != gNow.only);
		gNow = gAsked;
		return true;
	}

	std::string instrumentPixelCost(const std::string_view path, std::string code, const PixelCost& settings) {
		const auto bare = path.substr(0, path.find('?'));
		if (!settings.on || code.empty() || bare.size() < 3 || bare.substr(bare.size() - 3) != ".fs"
			|| (!settings.only.empty() && path.find(settings.only) == std::string_view::npos)
			|| code.find(kPixelCostViewMark) != std::string::npos) {
			return code;
		}
		// A fragment that may be dropped or moved in depth is tested against the depth after the shader, as it is
		// without the view; any other before it, as the buffer the shader now writes would otherwise have it. Read in
		// the text as the compiler takes it, a variant's switched-off discard and a comment's not counted; the whole
		// text if the preprocessor fails.
		auto taken = preprocessGlsl(ShaderStage::Fragment, bare, code);
		if (taken.empty()) {
			taken = code;
		}
		const bool early = !hasWord(taken, "discard") && !hasWord(taken, "gl_FragDepth") && !hasWord(taken, "early_fragment_tests");
		code.insert(afterVersion(code), "#extension GL_ARB_shader_clock : require\n#define main sfePixelCostMain\n");
		if (!code.empty() && code.back() != '\n') {
			code += '\n';
		}
		code += "#undef main\n";
		// The region of the pass's size (RenderHardwareInterface::setPixelCost): its head, then its pixels row by row.
		code += "#ifdef VULKAN\nlayout(set = " + std::to_string(kPixelCostSet) + ", binding = 0, std430) buffer SfePixelCost {\n#else\n"
			"layout(binding = " + std::to_string(kPixelCostBinding) + ", std430) buffer SfePixelCost {\n#endif\n"
			"    uint width;\n    uint height;\n    uint pad0;\n    uint pad1;\n    uint cycles[];\n} sfePixelCost;\n";
		if (early) {
			code += "layout(early_fragment_tests) in;\n";
		}
		// A coarse fragment (coarse shading) covers its block's pixels, as many as gl_FragCoord moves a fragment to the
		// next: its cycles shared among them. Read before the shader's main, outside any branch of it.
		code +=
			"void main() {\n"
			"    const ivec2 sfePixelCostSize = clamp(ivec2(round(abs(vec2(dFdx(gl_FragCoord.x), dFdy(gl_FragCoord.y))))), ivec2(1), ivec2(4));\n"
			"    const uvec2 sfePixelCostStart = clock2x32ARB();\n"
			"    sfePixelCostMain();\n"
			"    const uvec2 sfePixelCostEnd = clock2x32ARB();\n"
			"    const uint sfePixelCostShare = (sfePixelCostEnd.x - sfePixelCostStart.x) / uint(sfePixelCostSize.x * sfePixelCostSize.y);\n"
			"    const ivec2 sfePixelCostCorner = ivec2(gl_FragCoord.xy - 0.5 * vec2(sfePixelCostSize));\n"
			"    for (int sfePixelCostY = 0; sfePixelCostY < sfePixelCostSize.y; ++sfePixelCostY) {\n"
			"        for (int sfePixelCostX = 0; sfePixelCostX < sfePixelCostSize.x; ++sfePixelCostX) {\n"
			"            const uvec2 sfePixelCostAt = uvec2(sfePixelCostCorner + ivec2(sfePixelCostX, sfePixelCostY));\n"
			"            if (sfePixelCostAt.x < sfePixelCost.width && sfePixelCostAt.y < sfePixelCost.height) {\n"
			"                atomicAdd(sfePixelCost.cycles[sfePixelCostAt.y * sfePixelCost.width + sfePixelCostAt.x], sfePixelCostShare);\n"
			"            }\n"
			"        }\n"
			"    }\n"
			"}\n";
		return code;
	}

	std::string instrumentPixelCost(const std::string_view path, std::string code) {
		// Only where the shaders have a clock to read (RenderHardwareInterface::shaderClock).
		auto* engine = Engine::instance();
		if (!engine || !engine->rhi() || !engine->rhi()->shaderClock()) {
			return code;
		}
		return instrumentPixelCost(path, std::move(code), pixelCost());
	}
}
