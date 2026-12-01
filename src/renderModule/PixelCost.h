#pragma once
#include <cstdint>
#include <string>
#include <string_view>

namespace SFE::Render {
	// What each pixel's fragment shaders cost: the GPU's clock read as a shader starts and as it ends (GL_ARB_shader_clock,
	// on Vulkan VK_KHR_shader_clock) and the cycles between added up at the pixel over the frame, every pass's, into a
	// buffer with a region for each size a pass is drawn at (RenderHardwareInterface::setPixelCost; PixelCostPass, which
	// shows it over the picture as heat). A coarse fragment's cycles shared among the pixels it covers. Cycles a pixel's
	// work was under way, its waits on memory among them, not time it had the GPU to itself: where the frame's time goes
	// across the screen, not how many milliseconds. Not in it: compute passes (no pixel of their own), a fragment that
	// discards (it never reaches the end), and a pass of a size none of the regions has (a shadow map's). A shader that
	// may discard or writes its depth is tested late against the depth, as the buffer it adds to makes it, and so is timed
	// at its hidden fragments too; any other is tested early, as without the view. Nothing timed where the shaders have no
	// clock (RenderHardwareInterface::shaderClock).
	struct PixelCost {
		bool on = false;
		// A part of a fragment shader's path ("g_buffer_terrain"): only those are timed. Empty, all of them.
		std::string only;
		// The cycles shown as the coldest and as the hottest, on a log scale between.
		float least = 1000.f;
		float most = 1000000.f;
	};

	// What the view does now.
	PixelCost pixelCost();
	// What it is to do: the last ask not yet taken up, or what it does now. What an ask of a part of the settings starts from.
	PixelCost pixelCostWanted();
	// Whether the view is on or an ask of it waits to be taken up: while PixelCostPass is to be made.
	bool pixelCostBusy();
	// What it is to do from the next frame on (the bridge's pixelCost, the Graphics panel): PixelCostPass takes it up
	// before the frame's commands and has the shaders read again (RenderHardwareInterface::reloadShaders) where what is
	// timed changes.
	void askPixelCost(const PixelCost& wanted);
	// PixelCostPass::prepare: true once for each ask, and from then on pixelCost() is what was asked. `retime`: whether
	// what is timed changed (on, or which shaders), so the shaders must be read again.
	bool takePixelCostAsked(bool& retime);

	// What marks a fragment shader as one of the view's own (pixel_cost_view.fs): never timed.
	inline constexpr std::string_view kPixelCostViewMark = "SFE_PIXEL_COST_VIEW";

	// `code`, a shader's text (includes in, its variant's defines after the #version line), timed if `settings` time the
	// shader at `path` (with or without its variant after '?'): a fragment shader's (".fs"), the view on, `only` a part of
	// the path, not the view's own. Its main renamed and called between two reads of the clock by a main of its own,
	// which adds the difference at the pixel; early depth tests asked for unless it may discard or writes its depth.
	std::string instrumentPixelCost(std::string_view path, std::string code, const PixelCost& settings);
	// The same by pixelCost(), where the shaders have a clock (ShaderBase::loadShaderCode).
	std::string instrumentPixelCost(std::string_view path, std::string code);
}
