#pragma once

#include <algorithm>
#include <functional>
#include <string>

#include "componentsModule/MaterialComponent.h"

// How a material's fields become shader inputs. One place for the rules, used by the GPU material
// table and the draw lists.
namespace SFE::Render::MaterialRules {
	inline float cutoutCutoff(const float alphaCutoff, const bool alphaFromMaps, const std::string& fragmentShader) {
		if (alphaCutoff > 0.f) {
			return alphaCutoff;
		}
		if (alphaFromMaps) {
			return 0.18f;
		}
		if (fragmentShader == ComponentsModule::DefaultGBufferMaskedFS) {
			return 0.4f;
		}
		return 0.f;
	}

	// How it is drawn into the G-buffer: the ground as itself, else cut out exactly when its G-buffer shader discards
	// (the cutoff GpuMaterialTable gives it, or dithered), else solid.
	inline ComponentsModule::DrawClass drawClass(const ComponentsModule::MaterialComponent& material) {
		if (material.ground) {
			return ComponentsModule::DrawClass::Ground;
		}
		return material.alphaDither || cutoutCutoff(material.alphaCutoff, material.alphaFromMaps, material.fragmentShader) > 0.f
			? ComponentsModule::DrawClass::Cutout : ComponentsModule::DrawClass::Solid;
	}

	// The fragment shader a transparent material is drawn with: its own, or glass when it keeps a G-buffer default.
	inline std::string transparentShader(const ComponentsModule::MaterialComponent& material) {
		const auto& own = material.fragmentShader;
		const bool gBuffer = own.empty() || own == ComponentsModule::DefaultGBufferFS || own == ComponentsModule::DefaultGBufferMaskedFS
			|| own == ComponentsModule::DefaultGBufferSolidFS;
		return gBuffer ? ComponentsModule::DefaultGlassFS : own;
	}

	inline TextureHandle diffuseTexture(const ComponentsModule::Materials& materials) {
		for (uint8_t i = 0; i < materials.materialsCount; ++i) {
			if (materials.material[i].slot == SFE::DIFFUSE) {
				return materials.material[i].device();
			}
		}
		return {};
	}

	inline TextureHandle maskTexture(const ComponentsModule::Materials& materials) {
		TextureHandle spec{};
		TextureHandle rough{};
		for (uint8_t i = 0; i < materials.materialsCount; ++i) {
			const auto& slot = materials.material[i];
			if (slot.slot == SFE::ROUGHNESS) {
				rough = slot.device();
			}
			else if (slot.slot == SFE::SPECULAR) {
				spec = slot.device();
			}
		}
		if (rough) {
			return rough;
		}
		if (spec) {
			return spec;
		}
		return diffuseTexture(materials);
	}

	inline float gBufferMapMask(const ComponentsModule::Materials& materials, const bool alphaFromMaps) {
		float mask = 0.f;
		for (uint8_t i = 0; i < materials.materialsCount; ++i) {
			const int slot = materials.material[i].slot;
			if (slot == SFE::ROUGHNESS) {
				mask += 1.f;
			}
			else if (slot == SFE::METALLIC) {
				mask += 2.f;
			}
			else if (slot == SFE::SPECULAR) {
				mask += 4.f;
			}
		}
		if (alphaFromMaps) {
			mask += 8.f;
		}
		return mask;
	}

	inline float gBufferUvSel(const ComponentsModule::Materials& materials) {
		float sel = 0.f;
		for (uint8_t i = 0; i < materials.materialsCount; ++i) {
			if (materials.material[i].uvSet < 1) {
				continue;
			}
			switch (materials.material[i].slot) {
			case SFE::DIFFUSE: sel += 1.f; break;
			case SFE::NORMALS: sel += 2.f; break;
			case SFE::SPECULAR: sel += 4.f; break;
			case SFE::ROUGHNESS: sel += 8.f; break;
			case SFE::METALLIC: sel += 16.f; break;
			case SFE::SUBSURFACE: sel += 32.f; break;
			case SFE::OCCLUSION: sel += 64.f; break;
			case SFE::EMISSIVE: sel += 128.f; break;
			case SFE::TRANSMISSION: sel += 256.f; break;
			default: break;
			}
		}
		return sel;
	}

	// Which channel of its texture each of the material's maps is read from (SfeMaterial::channels, sfe_material_table.glsl),
	// two bits each, r 0 to a 3, the slot's own where its MaterialData names none (SFE::MapChannels): bits 0-1 and 2-3 a
	// normal map's x and y, read so with its z made again where bit 4 is set, as its rgb otherwise; then roughness from bit
	// 5 (green its own), metalness 7 (blue), specular 9, occlusion 11, height 13 and fur's length 15 (red). Whole in a float.
	inline float gBufferChannels(const ComponentsModule::Materials& materials) {
		uint32_t bits = (1u << 5) | (2u << 7);
		for (uint8_t i = 0; i < materials.materialsCount; ++i) {
			const auto& slot = materials.material[i];
			const auto& channels = slot.channels;
			const auto at = [&](const uint32_t shift) {
				bits = (bits & ~(3u << shift)) | ((channels.from[0] & 3u) << shift);
			};
			if (channels.count == 0) {
				continue;
			}
			switch (slot.slot) {
			case SFE::NORMALS:
				if (channels.count == 2) {
					bits = (bits & ~31u) | (channels.from[0] & 3u) | ((channels.from[1] & 3u) << 2) | 16u;
				}
				break;
			case SFE::ROUGHNESS: at(5); break;
			case SFE::METALLIC: at(7); break;
			case SFE::SPECULAR: at(9); break;
			case SFE::OCCLUSION: at(11); break;
			case SFE::HEIGHT: at(13); break;
			case SFE::FUR: at(15); break;
			default: break;
			}
		}
		return static_cast<float>(bits);
	}

	// Which textures a draw binds, independent of the scalar parameters.
	inline uint64_t textureKey(const ComponentsModule::Materials& materials) {
		uint64_t h = 1469598103934665603ull;
		const auto mix = [&](const uint64_t v) {
			h ^= v;
			h *= 1099511628211ull;
		};
		mix(materials.materialsCount);
		for (uint8_t i = 0; i < materials.materialsCount; ++i) {
			const auto& slot = materials.material[i];
			mix((static_cast<uint64_t>(slot.slot) << 32) | slot.device().id);
		}
		return h;
	}

	inline uint64_t materialHash(const ComponentsModule::MaterialComponent& material) {
		uint64_t h = 1469598103934665603ull;
		const auto mix = [&](const uint64_t v) {
			h ^= v;
			h *= 1099511628211ull;
		};
		mix(material.transparent ? 1ull : 0ull);
		mix(material.alphaFromMaps ? 1ull : 0ull);
		mix(material.alphaDither ? 1ull : 0ull);
		mix(static_cast<uint64_t>(material.opacity * 4096.f));
		mix(static_cast<uint64_t>(material.ior * 4096.f));
		mix(static_cast<uint64_t>(material.transmission * 4096.f));
		mix(static_cast<uint64_t>(material.roughness * 4096.f));
		mix(static_cast<uint64_t>(material.metallic * 4096.f));
		mix(static_cast<uint64_t>(material.alphaCutoff * 4096.f));
		mix(static_cast<uint64_t>(material.specFactor * 4096.f));
		mix(static_cast<uint64_t>(material.clearcoat * 4096.f));
		mix(static_cast<uint64_t>(material.clearcoatRough * 4096.f));
		mix(static_cast<uint64_t>(material.tint.x * 4096.f));
		mix(static_cast<uint64_t>(material.tint.y * 4096.f));
		mix(static_cast<uint64_t>(material.tint.z * 4096.f));
		mix(static_cast<uint64_t>(material.emissive.x * 4096.f));
		mix(static_cast<uint64_t>(material.emissive.y * 4096.f));
		mix(static_cast<uint64_t>(material.emissive.z * 4096.f));
		mix(static_cast<uint64_t>(material.sway));
		mix(static_cast<uint64_t>(material.dissolve * 4096.f));
		mix(material.decalSet);
		mix(material.ground ? 1ull : 0ull);
		mix(static_cast<uint64_t>(std::clamp(material.translucency, 0.f, 1.f) * 4096.f));
		mix(static_cast<uint64_t>((std::max)(material.thickness, 0.f) * 65536.f));
		mix(material.edgeFade ? 1ull : 0ull);
		mix(material.fillLight ? 1ull : 0ull);
		mix(static_cast<uint64_t>(std::clamp(material.skin, 0.f, 1.f) * 4096.f));
		for (const auto& lane : material.user) {
			for (size_t i = 0; i < 4; ++i) {
				mix(static_cast<uint64_t>(static_cast<int64_t>(lane[i] * 4096.f)));
			}
		}
		for (const auto& layer : material.triplanar) {
			for (const float bound : layer.uv) {
				mix(static_cast<uint64_t>(bound * 4096.f));
			}
			mix(static_cast<uint64_t>(layer.metres * 4096.f));
			mix(layer.rotated ? 1ull : 0ull);
		}
		const auto& relief = material.relief;
		mix(static_cast<uint64_t>(relief.depth * 65536.f));
		if (relief.depth > 0.f) {
			mix(static_cast<uint64_t>(relief.mid * 4096.f));
			mix(static_cast<uint64_t>(relief.steps * 16.f));
			mix(static_cast<uint64_t>(relief.shade * 4096.f));
			mix(static_cast<uint64_t>(relief.edgePixels * 64.f));
			mix(static_cast<uint64_t>(relief.far * 64.f));
			mix((relief.parallax ? 1u : 0u) | (relief.depthOffset ? 2u : 0u)
				| (relief.displace ? 4u : 0u) | (relief.invert ? 16u : 0u));
		}
		mix(static_cast<uint64_t>(static_cast<int64_t>(material.uvScale.x * 4096.f)));
		mix(static_cast<uint64_t>(static_cast<int64_t>(material.uvScale.y * 4096.f)));
		const auto& fur = material.fur;
		mix(static_cast<uint64_t>(fur.length * 65536.f));
		if (fur.length > 0.f) {
			mix(static_cast<uint64_t>(fur.shells * 16.f));
			mix(static_cast<uint64_t>(fur.density * 16.f));
			mix(static_cast<uint64_t>(fur.thickness * 4096.f));
			mix(static_cast<uint64_t>(static_cast<int64_t>(fur.droop * 4096.f)));
			mix(static_cast<uint64_t>(fur.rootShade * 4096.f));
			mix(static_cast<uint64_t>(fur.far * 64.f));
		}
		mix(material.materials.materialsCount);
		for (uint8_t i = 0; i < material.materials.materialsCount; ++i) {
			const auto& slot = material.materials.material[i];
			mix((static_cast<uint64_t>(slot.slot) << 32) | slot.device().id);
			mix(static_cast<uint64_t>(slot.uvSet));
			mix((static_cast<uint64_t>(slot.channels.count) << 8) | (static_cast<uint64_t>(slot.channels.from[0]) << 4) | slot.channels.from[1]);
		}
		if (material.vertexShader != ComponentsModule::DefaultGBufferVS) {
			mix(std::hash<std::string>{}(material.vertexShader));
		}
		if (material.fragmentShader != ComponentsModule::DefaultGBufferFS) {
			mix(std::hash<std::string>{}(material.fragmentShader));
		}
		return h;
	}
}
