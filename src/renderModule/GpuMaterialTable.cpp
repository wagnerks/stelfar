#include "GpuMaterialTable.h"

#include <algorithm>
#include <array>
#include <cmath>

#include "assetsModule/TextureStreaming.h"
#include "core/ECSHandler.h"
#include "core/Engine.h"
#include "logsModule/logger.h"
#include "renderModule/GpuMaterial.h"
#include "renderModule/MaterialRules.h"
#include "systemsModule/systems/RenderSystem.h"

namespace SFE::Render {
	namespace {
		// Whether `materials` lay a picture of the surface's own light (its EMISSIVE slot holds one).
		bool hasOwnLightPicture(const ComponentsModule::Materials& materials) {
			for (uint8_t i = 0; i < materials.materialsCount; ++i) {
				if (materials.material[i].slot == SFE::EMISSIVE && materials.material[i].texture) {
					return true;
				}
			}
			return false;
		}

		// The rules the passes used to apply per draw, resolved once per material.
		SfeMaterial makeGpuMaterial(const ComponentsModule::MaterialComponent& src) {
			const float cutoff = MaterialRules::cutoutCutoff(src.alphaCutoff, src.alphaFromMaps, src.fragmentShader);
			SfeMaterial m{};
			m.matRoughness = src.roughness;
			m.matMetallic = src.metallic;
			m.mapMask = MaterialRules::gBufferMapMask(src.materials, src.alphaFromMaps);
			// How it moves in the wind, for the vertex shaders: bit 32 a tree, bit 64 a plant.
			m.mapMask += src.sway == ComponentsModule::Sway::Bend ? 32.f : src.sway == ComponentsModule::Sway::Flutter ? 64.f : 0.f;
			// Bit 16 a thin sheet that light comes through (MaterialComponent::thin); how much of it is relief2.x.
			m.mapMask += src.thin() ? 16.f : 0.f;
			m.relief2[0] = std::clamp(src.translucency, 0.f, 1.f);
			// Bit 256 bounding a body (MaterialComponent::thickness): a cut-out's back faces lit as its inside, glass bending
			// what is behind it as far as the body is thick.
			m.mapMask += src.thick() ? 256.f : 0.f;
			m.fur2[3] = (std::max)(0.f, src.thickness);
			// Bit 512 crossed cards that fade turned edge-on to the eye (MaterialComponent::edgeFade).
			m.mapMask += src.edgeFade ? 512.f : 0.f;
			// Bit 1024 its own light a fill of its shade, dimmed with the sky's (MaterialComponent::fillLight).
			m.mapMask += src.fillLight ? 1024.f : 0.f;
			// Bit 2048 a fill with no picture of its own: it lights the shade in the surface's own colour as it is drawn --
			// its maps, its decals, the application's look over it -- times `emissive` (sfeGBufferOwnFill), near and far
			// alike, where a voxel or an impostor has no maps to read a picture from. A thing coloured by its numbers and
			// the application's hook (a rusted, dirtied piece) keeps its colours in the shade, each patch its own. A fill
			// with a picture (a drawn crown's) is that picture times `emissive`, as a glow is.
			m.mapMask += src.fillLight && !hasOwnLightPicture(src.materials) ? 2048.f : 0.f;
			m.alphaCutoff = src.alphaDither ? 1.78f : cutoff;
			m.uvSel = MaterialRules::gBufferUvSel(src.materials);
			m.channels = MaterialRules::gBufferChannels(src.materials);
			m.specFactor = src.specFactor;
			m.clearcoat = src.clearcoat;
			m.clearcoatRough = src.clearcoatRough;
			m.tint = Math::Vec3(src.tint.x, src.tint.y, src.tint.z);
			// Glass of no opacity is given a little, the colour it filters by; a surface that is not glass is as hidden as it says.
			m.opacity = src.opacity > 0.f || (src.transparent && src.transmission <= 0.f) ? src.opacity : 0.22f;
			m.transparent[0] = std::clamp(src.transmission, 0.f, 1.f);
			m.ior = src.ior > 1.f ? src.ior : 1.52f;
			m.casterOpacity = (src.opacity > 0.f && src.opacity < 0.999f) ? src.opacity : 1.f;
			m.shadowCutoff = src.alphaFromMaps ? -0.18f : cutoff;
			std::copy(std::begin(src.triplanar[0].uv), std::end(src.triplanar[0].uv), std::begin(m.triplanarUv));
			std::copy(std::begin(src.triplanar[1].uv), std::end(src.triplanar[1].uv), std::begin(m.triplanarUv2));
			for (size_t i = 0; i < ComponentsModule::MaterialComponent::kTriplanarLayers; ++i) {
				(i == 0 ? m.triplanarRepeat : m.triplanarRepeat2) = src.triplanar[i].metres > 0.f ? 1.f / src.triplanar[i].metres : 0.f;
				m.triplanarRotated += src.triplanar[i].rotated ? static_cast<float>(1u << i) : 0.f;
			}
			m.dissolve = src.dissolve;
			m.decalSet = static_cast<float>(src.decalSet);
			m.emissiveR = src.emissive.x;
			m.emissiveG = src.emissive.y;
			m.emissiveB = src.emissive.z;
			for (size_t lane = 0; lane < src.user.size(); ++lane) {
				for (size_t i = 0; i < 4; ++i) {
					m.user[lane][i] = src.user[lane][i];
				}
			}
			// Its relief, all of it 0 while it has no depth: the shaders look at the depth first.
			const auto& relief = src.relief;
			if (relief.depth > 0.f) {
				m.relief[0] = relief.depth;
				m.relief[1] = relief.mid;
				m.relief[2] = (std::max)(1.f, relief.steps);
				m.relief[3] = std::clamp(relief.shade, 0.f, 1.f);
				m.relief2[1] = (relief.parallax ? 1.f : 0.f) + (relief.depthOffset ? 2.f : 0.f) + (src.tessellated() ? 4.f : 0.f)
					+ (relief.invert ? 8.f : 0.f);
				m.relief2[2] = (std::max)(1.f, relief.edgePixels);
				m.relief2[3] = (std::max)(0.f, relief.far);
			}
			m.uvScale = Math::Vec2(src.uvScale.x, src.uvScale.y);
			// How much of it is skin: the G-buffer's scatter under it, and none for anything not said to be skin.
			m.skin = std::clamp(src.skin, 0.f, 1.f);
			// Its fur, all of it 0 where it is not drawn: the shaders look at the length first.
			if (src.furred()) {
				const auto& fur = src.fur;
				m.fur[0] = fur.length;
				m.fur[1] = std::clamp(std::floor(fur.shells), 1.f, 64.f);
				m.fur[2] = (std::max)(1.f, fur.density);
				m.fur[3] = std::clamp(fur.thickness, 0.05f, 1.f);
				m.fur2[0] = fur.droop;
				m.fur2[1] = std::clamp(fur.rootShade, 0.f, 1.f);
				m.fur2[2] = (std::max)(0.f, fur.far);
			}
			return m;
		}

		// What each of its textures asks for per pixel measured (TextureStreaming): one laid by the mesh's first UV set
		// as many texels across as the pixels one repeat covers, 1 over the times it repeats a unit; a layer laid by the
		// world's position as many as its metres cover. A texture on the second set is taken as laid once a unit.
		std::vector<AssetsModule::TextureStreaming::TextureUse> usesOf(const ComponentsModule::MaterialComponent& src) {
			std::vector<AssetsModule::TextureStreaming::TextureUse> uses;
			const float repeat = (std::min)(std::abs(src.uvScale.x), std::abs(src.uvScale.y));
			for (uint8_t i = 0; i < src.materials.materialsCount; ++i) {
				const auto& data = src.materials.material[i];
				const auto texture = data.device();
				if (!texture) {
					continue;
				}
				AssetsModule::TextureStreaming::TextureUse use{ texture.id };
				switch (data.slot) {
				case TRIPLANAR_ALBEDO:
				case TRIPLANAR_NORMALS:
					use.perMetre = src.triplanar[0].metres;
					break;
				case TRIPLANAR2_ALBEDO:
				case TRIPLANAR2_NORMALS:
					use.perMetre = src.triplanar[1].metres;
					break;
				default:
					use.perUv = data.uvSet == 0 && repeat > 0.f ? 1.f / (std::max)(repeat, 1e-3f) : 1.f;
					break;
				}
				uses.push_back(use);
			}
			return uses;
		}

		// TextureStreaming told of a hold that changed whether the entry is held, or whether by anything unmeasured.
		void tellHeld(const uint32_t index, const uint32_t refs, const uint32_t measuredRefs, const uint32_t refsBefore, const uint32_t measuredBefore) {
			if ((refs > 0) != (refsBefore > 0) || (refs > measuredRefs) != (refsBefore > measuredBefore)) {
				AssetsModule::TextureStreaming::materialHeld(index, refs, measuredRefs);
			}
		}
	}

	GpuMaterialTable::GpuMaterialTable() = default;
	GpuMaterialTable::~GpuMaterialTable() {
		// None once the engine has gone: its RHI took it with it.
		if (Singleton<Engine>::isAlive() && Engine::instance()->rhi()) {
			letGoOfDevice();
		}
	}

	void GpuMaterialTable::letGoOfDevice() {
		std::lock_guard lock(mMutex);
		if (mBuffer) {
			Engine::instance()->rhi()->destroyBuffer(mBuffer);
		}
		mBuffer = {};
		mCapacity = 0;
	}

	uint32_t GpuMaterialTable::acquire(const ComponentsModule::MaterialComponent& material, const bool measured) {
		const auto hash = MaterialRules::materialHash(material);
		std::lock_guard lock(mMutex);
		if (const auto it = mIndexByHash.find(hash); it != mIndexByHash.end()) {
			auto& state = mStates[it->second];
			const uint32_t refsBefore = state.refs;
			const uint32_t measuredBefore = state.measuredRefs;
			++state.refs;
			state.measuredRefs += measured ? 1 : 0;
			tellHeld(it->second, state.refs, state.measuredRefs, refsBefore, measuredBefore);
			return it->second;
		}

		uint32_t index = 0;
		if (!mFree.empty()) {
			index = mFree.back();
			mFree.pop_back();
		}
		else {
			index = static_cast<uint32_t>(mEntries.size());
			mEntries.emplace_back();
			mStates.emplace_back();
		}
		auto entry = makeGpuMaterial(material);
		auto& state = mStates[index];
		state = { hash, 1, measured ? 1u : 0u, {} };
		AssetsModule::TextureStreaming::material(index, usesOf(material));
		AssetsModule::TextureStreaming::materialHeld(index, state.refs, state.measuredRefs);
		if (material.transparent) {
			constexpr std::array kMaps{ SFE::DIFFUSE, SFE::NORMALS, SFE::ROUGHNESS, SFE::TRANSMISSION };
			for (size_t map = 0; map < kMaps.size(); ++map) {
				for (uint8_t i = 0; i < material.materials.materialsCount; ++i) {
					if (material.materials.material[i].slot == kMaps[map]) {
						state.slots[map] = acquireTransparentSlot(material.materials.material[i].device());
						break;
					}
				}
				(map == 0 ? entry.albedoSlot : entry.transparent[static_cast<int>(map)]) = static_cast<float>(state.slots[map]);
			}
		}
		mEntries[index] = entry;
		mIndexByHash.emplace(hash, index);
		mDirty.push_back(index);
		return index;
	}

	void GpuMaterialTable::hold(const uint32_t index, const bool measured) {
		std::lock_guard lock(mMutex);
		if (index < mStates.size() && mStates[index].refs > 0) {
			auto& state = mStates[index];
			const uint32_t refsBefore = state.refs;
			const uint32_t measuredBefore = state.measuredRefs;
			++state.refs;
			state.measuredRefs += measured ? 1 : 0;
			tellHeld(index, state.refs, state.measuredRefs, refsBefore, measuredBefore);
		}
	}

	void GpuMaterialTable::release(const uint32_t index, const bool measured) {
		std::lock_guard lock(mMutex);
		if (index >= mStates.size() || mStates[index].refs == 0) {
			return;
		}
		auto& state = mStates[index];
		const uint32_t refsBefore = state.refs;
		const uint32_t measuredBefore = state.measuredRefs;
		--state.refs;
		state.measuredRefs -= measured && state.measuredRefs > 0 ? 1 : 0;
		tellHeld(index, state.refs, state.measuredRefs, refsBefore, measuredBefore);
		if (state.refs > 0) {
			return;
		}
		mIndexByHash.erase(state.hash);
		for (const uint32_t slot : state.slots) {
			releaseTransparentSlot(slot);
		}
		state = {};
		mFree.push_back(index);
	}

	void GpuMaterialTable::reset() {
		std::lock_guard lock(mMutex);
		for (uint32_t index = 0; index < mStates.size(); ++index) {
			if (mStates[index].refs > 0) {
				AssetsModule::TextureStreaming::materialHeld(index, 0, 0);
			}
		}
		mIndexByHash.clear();
		mEntries.clear();
		mStates.clear();
		mFree.clear();
		mDirty.clear();
		mTransparentTextures.assign(1, TextureHandle{});
		mTransparentRefs.assign(1, 0);
	}

	size_t GpuMaterialTable::liveEntries() {
		std::lock_guard lock(mMutex);
		return mIndexByHash.size();
	}

	SfeMaterial GpuMaterialTable::entry(const uint32_t index) {
		std::lock_guard lock(mMutex);
		return index < mEntries.size() ? mEntries[index] : SfeMaterial{};
	}

	uint32_t GpuMaterialTable::acquireTransparentSlot(const TextureHandle texture) {
		if (!texture) {
			return 0;
		}
		for (size_t i = 1; i < mTransparentTextures.size(); ++i) {
			if (mTransparentRefs[i] > 0 && mTransparentTextures[i].id == texture.id) {
				++mTransparentRefs[i];
				return static_cast<uint32_t>(i);
			}
		}
		for (size_t i = 1; i < mTransparentTextures.size(); ++i) {
			if (mTransparentRefs[i] == 0) {
				mTransparentTextures[i] = texture;
				mTransparentRefs[i] = 1;
				return static_cast<uint32_t>(i);
			}
		}
		if (mTransparentTextures.size() == kTransparentTextureSlots) {
			LogsModule::Logger::LOG_WARNING("GpuMaterialTable: more than %zu textures of transparent materials in use, the rest draw without", kTransparentTextureSlots - 1);
			return 0;
		}
		mTransparentTextures.push_back(texture);
		mTransparentRefs.push_back(1);
		return static_cast<uint32_t>(mTransparentTextures.size() - 1);
	}

	void GpuMaterialTable::releaseTransparentSlot(const uint32_t slot) {
		if (slot == 0 || slot >= mTransparentRefs.size() || mTransparentRefs[slot] == 0) {
			return;
		}
		if (--mTransparentRefs[slot] == 0) {
			mTransparentTextures[slot] = {};
		}
	}

	std::vector<TextureHandle> GpuMaterialTable::transparentTextures() {
		std::lock_guard lock(mMutex);
		return mTransparentTextures;
	}

	BufferHandle GpuMaterialTable::upload() {
		std::lock_guard lock(mMutex);
		auto* rhi = Engine::instance()->rhi();
		if (!mBuffer || mEntries.size() > mCapacity) {
			if (mBuffer) {
				// Frames already recorded may still read it; the RHI keeps it until they have finished.
				rhi->destroyBuffer(mBuffer);
			}
			mCapacity = mCapacity ? mCapacity : 256;
			while (mCapacity < mEntries.size()) {
				mCapacity *= 2;
			}
			BufferDesc desc;
			desc.size = mCapacity * sizeof(SfeMaterial);
			desc.usage = BufferUsage::Storage;
			desc.cpuAccess = CpuAccess::None;
			desc.debugName = "GpuMaterialTable";
			desc.always = "every material drawn is read from it";
			mBuffer = rhi->createBuffer(desc);
			mDirty.resize(mEntries.size());
			for (uint32_t i = 0; i < mDirty.size(); ++i) {
				mDirty[i] = i;
			}
		}
		// In runs of neighbouring entries.
		std::sort(mDirty.begin(), mDirty.end());
		mDirty.erase(std::unique(mDirty.begin(), mDirty.end()), mDirty.end());
		for (size_t i = 0; i < mDirty.size();) {
			size_t end = i + 1;
			while (end < mDirty.size() && mDirty[end] == mDirty[end - 1] + 1) {
				++end;
			}
			const uint32_t first = mDirty[i];
			const size_t count = end - i;
			if (first + count <= mEntries.size()) {
				rhi->updateBuffer(mBuffer, first * sizeof(SfeMaterial), count * sizeof(SfeMaterial), mEntries.data() + first);
			}
			i = end;
		}
		mDirty.clear();
		return mBuffer;
	}
}
