#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace AssetsModule {
	class Texture;

	// A material's map packed with others in one image -- a ground's colour and height in one picture, its normal's x and
	// y, roughness and occlusion in another -- taken out as a map of its own, laid as a material reads one.

	// `channels` names the image's channels the map is in, in the map's own order, letters of "rgba":
	//  - one: a grey map, that channel in red, green and blue, so a slot reading any one of them reads it (roughness reads
	//    green, occlusion and height red);
	//  - two: a normal map's x and y, as they are, and its z made again from them, the vector of unit length pointing out
	//    of the surface: blue, as a normal map of three has it;
	//  - three: red, green and blue from them;
	//  - four: all four.
	// Alpha is opaque unless four are named. In place, over `texels` RGBA8 texels; false, and nothing changed, when
	// `channels` is none of these.
	bool unpackChannels(unsigned char* rgba, size_t texels, std::string_view channels);

	// The map `channels` names (unpackChannels) of the image file `path` names, unflipped, as a texture of its own: RGBA8
	// with its levels, kept by the path, the channels and the file's time, so a file written since is read again.
	// TextureHandler::mDefaultTex, which is not isValid(), when the file does not read or `channels` is not a map. Any
	// thread, as TextureHandler::loadTexture.
	Texture* unpackedTexture(const std::string& path, std::string_view channels);
}
