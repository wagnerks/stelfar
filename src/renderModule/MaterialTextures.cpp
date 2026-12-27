#include "MaterialTextures.h"

#include <mutex>

#include "assetsModule/TextureHandler.h"
#include "core/Engine.h"
#include "renderModule/DeviceLife.h"

namespace SFE::Render {
	namespace {
		TextureHandle solidTexture(const uint8_t r, const uint8_t g, const uint8_t b, const uint8_t a = 255) {
			TextureDesc desc;
			desc.width = 1;
			desc.height = 1;
			desc.format = TextureFormat::RGBA8;
			desc.debugName = "Material plain texel";
			const uint8_t px[4] = { r, g, b, a };
			return Engine::instance()->rhi()->createTexture(desc, px);
		}
	}

	DescriptorSetLayoutDesc materialTextureLayout() {
		DescriptorSetLayoutDesc desc;
		for (uint32_t binding = SFE::DIFFUSE; binding <= SFE::FUR; ++binding) {
			// The relief's height map the tessellation's too, moving the mesh by it; the fur's length the vertex shader's,
			// raising its shells by it (g_buffer_fur.vs).
			const bool heights = binding == SFE::HEIGHT;
			desc.bindings.emplace_back(binding, DescriptorType::CombinedImageSampler,
				heights ? ShaderStage::Fragment | ShaderStage::TessEval
				: binding == SFE::FUR ? ShaderStage::Fragment | ShaderStage::Vertex : ShaderStage::Fragment);
		}
		return desc;
	}

	namespace {
		// The plain texels a material without a map reads, made as they are first asked for and let go of with the device
		// (Render::DeviceLife).
		struct Plain {
			TextureHandle gray;
			TextureHandle black;
			TextureHandle clear;
			PlainTexel white;
			PlainTexel normal;
		};

		// What a material's maps are read with, as a file's texture is (TextureHandler): repeating, trilinear, and
		// anisotropic, or a surface seen at a glancing angle smears.
		SamplerHandle mapSampler() {
			SamplerDesc desc;
			desc.minFilter = FilterMode::LinearMipmapLinear;
			desc.magFilter = FilterMode::Linear;
			desc.addressU = AddressMode::Repeat;
			desc.addressV = AddressMode::Repeat;
			desc.addressW = AddressMode::Repeat;
			desc.maxAnisotropy = 16.f;
			return Engine::instance()->rhi()->createSampler(desc);
		}

		Plain& plain() {
			static Plain all;
			static std::mutex making;
			static DeviceLife::Membership life("material plain texels", DeviceLife::Layer::Assets, [] {
				std::lock_guard lock(making);
				auto* rhi = Engine::instance()->rhi();
				for (auto* texture : { &all.gray, &all.black, &all.clear, &all.white.texture, &all.normal.texture }) {
					if (*texture) {
						rhi->destroyTexture(*texture);
					}
					*texture = {};
				}
				if (all.white.sampler) {
					rhi->destroySampler(all.white.sampler);
				}
				all.white.sampler = all.normal.sampler = {};
			}, [] {});
			std::lock_guard lock(making);
			if (!all.gray) {
				all.gray = solidTexture(128, 128, 128);
				all.black = solidTexture(0, 0, 0);
				// Clear, alpha too: the G-buffer reads a subsurface amount from the alpha when red is empty, and an opaque
				// default made every material without a map scatter light like skin.
				all.clear = solidTexture(0, 0, 0, 0);
				const auto sampler = mapSampler();
				all.white = { solidTexture(255, 255, 255), sampler };
				all.normal = { solidTexture(127, 127, 255), sampler };
			}
			return all;
		}
	}

	TextureHandle defaultHeightTexture() {
		return plain().gray;
	}

	const PlainTexel* whiteTexel() {
		return &plain().white;
	}

	TextureHandle clearTexture() {
		return plain().clear;
	}

	const PlainTexel* flatNormalTexel() {
		return &plain().normal;
	}

	std::vector<WriteDescriptor> materialTextureWrites(const DescriptorSetHandle set, const ComponentsModule::Materials& materials) {
		const auto& all = plain();
		const auto gray = all.gray;
		const auto black = all.black;
		const auto clear = all.clear;
		const auto* white = whiteTexel();
		const auto* normal = flatNormalTexel();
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
			// The set runs DIFFUSE..FUR: a transmission map is the transparent pass's.
			if (const auto texture = slot.slot <= SFE::FUR ? slot.device() : TextureHandle{}) {
				writes.push_back({ .set = set, .binding = static_cast<uint32_t>(slot.slot), .images{ { texture, sampler } } });
			}
		}
		return writes;
	}

	bool texturesLive(const ComponentsModule::Materials& materials) {
		const auto* rhi = Engine::instance()->rhi();
		for (uint8_t i = 0; i < materials.materialsCount; ++i) {
			const auto texture = materials.material[i].device();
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
			const auto* white = whiteTexel();
			auto* rhi = Engine::instance()->rhi();
			set = Held<DescriptorSetHandle>(rhi->allocateDescriptorSet(layout));
			rhi->updateDescriptorSets({ { .set = set, .binding = binding, .images{ { texture ? texture : white->texture, white->sampler } } } });
		}
		return set;
	}
}
