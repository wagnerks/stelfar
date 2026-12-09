#include "TextRenderer.h"


namespace SFE::Render {
	void Font::clear() const {
		if (!Singleton<Engine>::isAlive()) {
			return;
		}
		auto* rhi = Engine::instance()->rhi();
		if (!rhi || !mAtlasTex) {
			return;
		}
		rhi->destroyTexture(mAtlasTex);
	}

	void Font::putOnDevice(const TextureDesc& desc, const SamplerDesc& samplerDesc, const std::vector<unsigned char>& pixels) {
		auto* rhi = Engine::instance()->rhi();
		auto named = desc;
		named.debugName = "Font atlas";
		mAtlasTex = rhi->createTexture(named);
		mAtlasSampler = rhi->createSampler(samplerDesc);
		rhi->updateTexture(mAtlasTex, 0, 0, desc.width, desc.height, TextureFormat::R8, pixels.data());
	}
}
