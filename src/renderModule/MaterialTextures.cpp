#include "MaterialTextures.h"

#include "assetsModule/TextureHandler.h"
#include "core/Engine.h"

namespace SFE::Render {
	namespace {
		TextureHandle solidTexture(const uint8_t r, const uint8_t g, const uint8_t b, const uint8_t a = 255) {
			TextureDesc desc;
			desc.width = 1;
			desc.height = 1;
			desc.format = TextureFormat::RGBA8;
			const uint8_t px[4] = { r, g, b, a };
			return Engine::instance()->rhi()->createTexture(desc, px);
		}
	}

	DescriptorSetLayoutDesc materialTextureLayout() {
		DescriptorSetLayoutDesc desc;
		for (uint32_t binding = SFE::DIFFUSE; binding <= SFE::FUR; ++binding) {
			// The maps a relief's height is read from (SFE::Relief::Channel) the tessellation's too, moving the mesh by it;
			// the fur's length the vertex shader's, raising its shells by it (g_buffer_fur.vs).
			const bool heights = binding == SFE::HEIGHT || binding == SFE::DIFFUSE || binding == SFE::NORMALS;
			desc.bindings.emplace_back(binding, DescriptorType::CombinedImageSampler,
				heights ? ShaderStage::Fragment | ShaderStage::TessEval
				: binding == SFE::FUR ? ShaderStage::Fragment | ShaderStage::Vertex : ShaderStage::Fragment);
		}
		return desc;
	}

	TextureHandle defaultHeightTexture() {
		static const TextureHandle gray = solidTexture(128, 128, 128);
		return gray;
	}

	std::vector<WriteDescriptor> materialTextureWrites(const DescriptorSetHandle set, const ComponentsModule::Materials& materials) {
		static const TextureHandle black = solidTexture(0, 0, 0);
		const TextureHandle gray = defaultHeightTexture();
		// Clear, alpha too: the G-buffer reads a subsurface amount from the alpha when red is empty, and an opaque
		// default made every material without a map scatter light like skin.
		static const TextureHandle clear = solidTexture(0, 0, 0, 0);
		const auto* white = AssetsModule::TextureHandler::instance()->loadTexture("white.png");
		const auto* normal = AssetsModule::TextureHandler::instance()->loadTexture("defaultNormal.png");
		const auto sampler = white->sampler;

		std::vector<WriteDescriptor> writes{
			{ .set = set, .binding = SFE::DIFFUSE, .images{ { white->texture, white->sampler } } },
			{ .set = set, .binding = SFE::NORMALS, .images{ { normal->texture, normal->sampler } } },
			{ .set = set, .binding = SFE::SPECULAR, .images{ { black, sampler } } },
			{ .set = set, .binding = SFE::ROUGHNESS, .images{ { gray, sampler } } },
			{ .set = set, .binding = SFE::METALLIC, .images{ { black, sampler } } },
			{ .set = set, .binding = SFE::SUBSURFACE, .images{ { clear, sampler } } },
			{ .set = set, .binding = SFE::TRIPLANAR_ALBEDO, .images{ { white->texture, white->sampler } } },
			{ .set = set, .binding = SFE::TRIPLANAR_NORMALS, .images{ { normal->texture, normal->sampler } } },
			{ .set = set, .binding = SFE::TRIPLANAR2_ALBEDO, .images{ { white->texture, white->sampler } } },
			{ .set = set, .binding = SFE::TRIPLANAR2_NORMALS, .images{ { normal->texture, normal->sampler } } },
			{ .set = set, .binding = SFE::OCCLUSION, .images{ { white->texture, white->sampler } } }, // nothing shut out
			{ .set = set, .binding = SFE::EMISSIVE, .images{ { white->texture, white->sampler } } }, // all of `emissive`
			// The application's own: nothing, until its material gives them.
			{ .set = set, .binding = SFE::USER0, .images{ { clear, sampler } } },
			{ .set = set, .binding = SFE::USER1, .images{ { clear, sampler } } },
			{ .set = set, .binding = SFE::USER2, .images{ { clear, sampler } } },
			{ .set = set, .binding = SFE::USER3, .images{ { clear, sampler } } },
			// Level with the mesh everywhere: a relief's mid, 0.5, whatever its own.
			{ .set = set, .binding = SFE::HEIGHT, .images{ { gray, sampler } } },
			// Its fur's whole length everywhere.
			{ .set = set, .binding = SFE::FUR, .images{ { white->texture, white->sampler } } },
		};
		for (uint8_t i = 0; i < materials.materialsCount; ++i) {
			const auto& slot = materials.material[i];
			if (slot.texture) {
				writes.push_back({ .set = set, .binding = static_cast<uint32_t>(slot.slot), .images{ { slot.texture, sampler } } });
			}
		}
		return writes;
	}

	bool texturesLive(const ComponentsModule::Materials& materials) {
		const auto* rhi = Engine::instance()->rhi();
		for (uint8_t i = 0; i < materials.materialsCount; ++i) {
			const auto texture = materials.material[i].texture;
			if (texture && rhi->getNativeTextureId(texture) == 0) {
				return false;
			}
		}
		return true;
	}

	DescriptorSetHandle SingleTextureSets::get(const DescriptorSetLayoutHandle layout, const uint32_t binding, TextureHandle texture) {
		if (texture && Engine::instance()->rhi()->getNativeTextureId(texture) == 0) {
			texture = {};
		}
		auto& set = mSets[texture.id];
		if (!set) {
			const auto* white = AssetsModule::TextureHandler::instance()->loadTexture("white.png");
			auto* rhi = Engine::instance()->rhi();
			set = rhi->allocateDescriptorSet(layout);
			rhi->updateDescriptorSets({ { .set = set, .binding = binding, .images{ { texture ? texture : white->texture, white->sampler } } } });
		}
		return set;
	}
}
