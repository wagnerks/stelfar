#include "renderModule/MaterialRounds.h"

#include <algorithm>
#include <cstdlib>
#include <mutex>
#include <unordered_map>

#include "assetsModule/shaderModule/ShaderBase.h"
#include "assetsModule/shaderModule/ShaderReloads.h"

namespace SFE::Render::Rounds {
	namespace {
		constexpr std::string_view kRoundVariant = "SFE_ROUND=";
		constexpr std::string_view kDepthRoundVariant = "SFE_DEPTH_ROUND";

		std::string withVariant(const std::string& fragmentShader, const std::string_view item) {
			return fragmentShader + (fragmentShader.find('?') == std::string::npos ? '?' : '&') + std::string(item);
		}

		// Where an item of a variant name starts, after '?' or '&' and running to the next or the end; npos without it.
		size_t variantItem(const std::string& fragmentShader, const std::string_view item, const bool whole) {
			for (size_t at = fragmentShader.find(item); at != std::string::npos; at = fragmentShader.find(item, at + 1)) {
				const auto end = at + item.size();
				if (at > 0 && (fragmentShader[at - 1] == '?' || fragmentShader[at - 1] == '&')
					&& (!whole || end == fragmentShader.size() || fragmentShader[end] == '&')) {
					return at;
				}
			}
			return std::string::npos;
		}
	}

	Declared declaredIn(const std::string_view code) {
		Declared declared;
		const auto atLineStart = [code](const size_t at) {
			const auto lineStart = code.rfind('\n', at);
			return code.find_first_not_of(" \t", lineStart == std::string_view::npos ? 0 : lineStart + 1) == at;
		};
		const auto endsWord = [code](const size_t after) {
			return after == code.size() || code[after] == ' ' || code[after] == '\t' || code[after] == '\r' || code[after] == '\n';
		};
		constexpr std::string_view kRounds = "#define SFE_ROUNDS";
		for (size_t at = code.find(kRounds); at != std::string_view::npos; at = code.find(kRounds, at + 1)) {
			if (atLineStart(at) && endsWord(at + kRounds.size())) {
				declared.rounds = static_cast<uint32_t>(std::clamp(std::atoi(std::string(code.substr(at + kRounds.size(), 12)).c_str()),
					1, static_cast<int>(kMostRounds)));
				break;
			}
		}
		constexpr std::string_view kCoarse = "#define SFE_COARSE_SHADING";
		for (size_t at = code.find(kCoarse); at != std::string_view::npos; at = code.find(kCoarse, at + 1)) {
			if (atLineStart(at) && endsWord(at + kCoarse.size())) {
				declared.coarse = true;
				break;
			}
		}
		return declared;
	}

	Declared declaredBy(const std::string& fragmentShader) {
		static std::mutex mutex;
		static std::unordered_map<std::string, Declared> known;
		static uint32_t readAt = 0;
		std::lock_guard lock(mutex);
		// Read again once the shaders are: a file that takes up rounds or gives them up is drawn so from then on.
		if (const auto reloads = SFE::ShaderModule::shaderReloads(); reloads != readAt) {
			readAt = reloads;
			known.clear();
		}
		if (const auto it = known.find(fragmentShader); it != known.end()) {
			return it->second;
		}
		const auto code = fragmentShader.empty() ? std::string() : SFE::ShaderModule::ShaderBase::loadShaderCode(fragmentShader);
		const auto declared = declaredIn(code);
		known.emplace(fragmentShader, declared);
		return declared;
	}

	uint32_t leftWords(const uint32_t width, const uint32_t height, const uint32_t rounds) {
		const uint64_t plane = (static_cast<uint64_t>(width) * height + 31u) / 32u;
		return static_cast<uint32_t>(plane * (std::clamp(rounds, 1u, kMostRounds) - 1u));
	}

	std::vector<std::string> shaders(const std::string& fragmentShader, const uint32_t rounds) {
		if (rounds <= 1) {
			return { fragmentShader };
		}
		std::vector<std::string> out{ withVariant(fragmentShader, kDepthRoundVariant) };
		for (uint32_t round = 0; round < rounds; ++round) {
			out.push_back(withVariant(fragmentShader, std::string(kRoundVariant) + std::to_string(round)));
		}
		return out;
	}

	void state(GraphicsPipelineDesc& desc, const std::string& fragmentShader, const Declared& declared) {
		if (variantItem(fragmentShader, kDepthRoundVariant, true) != std::string::npos) {
			desc.colorWrite = false;
			desc.depthStencilState.depthWrite = true;
			desc.depthStencilState.depthCompareOp = CompareOp::Greater;
			desc.depthStencilState.stencil = { .enabled = true, .compareOp = CompareOp::Always, .passOp = StencilOp::Replace,
				.reference = kToShade };
			return;
		}
		const auto at = variantItem(fragmentShader, kRoundVariant, false);
		if (at == std::string::npos) {
			// One round: drawn as it is, its depth and tests each pixel's (the depth is the fixed function's), shaded a
			// block at once where it says so.
			if (declared.rounds <= 1) {
				desc.coarseShading = declared.coarse;
			}
			return;
		}
		const auto round = static_cast<uint32_t>(std::clamp(std::atoi(fragmentShader.c_str() + at + kRoundVariant.size()), 0,
			static_cast<int>(kMostRounds) - 1));
		desc.depthStencilState.depthWrite = false;
		desc.depthStencilState.depthCompareOp = CompareOp::GreaterEqual;
		// None marks the stencil: a mark made at the test could not be taken back by a discard after it, so a round that
		// marked could not test before it shades, and shaded every pixel of the ground hidden under grass. A round leaves
		// pixels to the next by its bits (sfe_rounds.glsl), put in the stencil before the next (leftState).
		desc.depthStencilState.stencil = { .enabled = true, .compareOp = CompareOp::Equal, .passOp = StencilOp::Keep,
			.reference = stencilOf(round), .compareMask = stencilOf(kMostRounds - 1), .writeMask = 0 };
		desc.coarseShading = declared.coarse;
	}

	std::string leftShader(const uint32_t round) {
		return std::string("shaders/rounds_left.fs?") + std::string(kRoundVariant) + std::to_string(round);
	}

	void leftState(GraphicsPipelineDesc& desc, const uint32_t round) {
		desc.colorWrite = false;
		desc.depthStencilState.depthTest = false;
		desc.depthStencilState.depthWrite = false;
		// Where the pixel holds the round before's bits (the depth round's first), its own bit set too.
		desc.depthStencilState.stencil = { .enabled = true, .compareOp = CompareOp::Equal, .passOp = StencilOp::Replace,
			.reference = stencilOf(round), .compareMask = stencilOf(round - 1), .writeMask = static_cast<uint8_t>(1u << round) };
	}
}
