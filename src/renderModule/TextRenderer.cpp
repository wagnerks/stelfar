#include "TextRenderer.h"


namespace SFE::Render {
	void Font::clear() {
		auto* rhi = Singleton<Engine>::isAlive() ? Engine::instance()->rhi() : nullptr;
		if (rhi && mAtlasTex) {
			rhi->destroyTexture(mAtlasTex);
		}
		if (rhi && mAtlasSampler) {
			rhi->destroySampler(mAtlasSampler);
		}
		mAtlasTex = {};
		mAtlasSampler = {};
	}

	void Font::putOnDevice(const TextureDesc& desc, const SamplerDesc& samplerDesc, const std::vector<unsigned char>& pixels) {
		auto* rhi = Engine::instance()->rhi();
		auto named = desc;
		named.debugName = "Font atlas";
		named.always = "text is written by it";
		mAtlasTex = rhi->createTexture(named);
		mAtlasSampler = rhi->createSampler(samplerDesc);
		rhi->updateTexture(mAtlasTex, 0, 0, desc.width, desc.height, TextureFormat::R8, pixels.data());
	}
}
