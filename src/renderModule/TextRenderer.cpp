#include "TextRenderer.h"

#include "renderModule/DeviceThread.h"

namespace SFE::Render {
	void Font::clear() const {
		if (!Singleton<Engine>::isAlive()) {
			return;
		}
		auto* rhi = Engine::instance()->rhi();
		if (!rhi || !mAtlasTex) {
			return;
		}
		const auto atlas = mAtlasTex;
		DeviceThread::make([rhi, atlas] { rhi->destroyTexture(atlas); }, "Font atlas");
	}

	void Font::putOnDevice(const TextureDesc& desc, const SamplerDesc& samplerDesc, const std::vector<unsigned char>& pixels) {
		auto* rhi = Engine::instance()->rhi();
		DeviceThread::make([&] {
			mAtlasTex = rhi->createTexture(desc);
			mAtlasSampler = rhi->createSampler(samplerDesc);
			rhi->updateTexture(mAtlasTex, 0, 0, desc.width, desc.height, TextureFormat::R8, pixels.data());
		}, "Font atlas");
	}
}
