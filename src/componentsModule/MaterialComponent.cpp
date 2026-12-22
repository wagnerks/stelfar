#include "MaterialComponent.h"

#include "assetsModule/TextureHandler.h"

namespace SFE {
	Render::TextureHandle deviceTexture(const AssetsModule::Texture* texture) {
		return texture ? texture->texture : Render::TextureHandle{};
	}
}
