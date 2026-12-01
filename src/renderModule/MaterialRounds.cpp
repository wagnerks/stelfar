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
				declared.rounds = static_cast<uint32_t>((std::max)(1, std::atoi(std::string(code.substr(at + kRounds.size(), 12)).c_str())));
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
		const auto round = static_cast<uint32_t>((std::max)(0, std::atoi(fragmentShader.c_str() + at + kRoundVariant.size())));
		desc.depthStencilState.depthWrite = false;
		desc.depthStencilState.depthCompareOp = CompareOp::GreaterEqual;
		desc.depthStencilState.stencil = { .enabled = true, .compareOp = CompareOp::Equal,
			.passOp = round + 1 < declared.rounds ? StencilOp::Zero : StencilOp::Keep, .reference = kToShade };
		desc.coarseShading = declared.coarse;
	}
}
