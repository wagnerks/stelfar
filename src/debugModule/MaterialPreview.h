#pragma once

#include <string>

namespace Json {
	class Value;
}

namespace SFE::Debug::MaterialPreview {
	// A ball in the world with a material made of maps named by file -- albedo, normal, height, roughness, occlusion --
	// and its relief (SFE::Relief) and tiling set by hand: to look a material over in the scene's own light, edge-on as
	// well as square on, its relief standing out of the ball's outline where it is displaced.

	// The "Material preview" window's contents (ImGuiPass). What it changes goes to `command`, queued: it runs at the
	// start of the next frame, as any other.
	void panel();

	// The bridge command "materialPreview": what commandHelp says. Then what the ball is.
	std::string command(const Json::Value& args);
	const char* commandHelp();
}
