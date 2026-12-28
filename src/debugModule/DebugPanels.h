#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "mathModule/Forward.h"

namespace SFE::DebugPanels {
	// The debug UI: a bar of menus along the top of the screen and the windows opened from it (ImGuiPass draws it). A
	// window is an item of a menu, opened and closed there or by its own close button, and stays open or closed across
	// runs (the ImGui context's settings, imgui.ini). A window that opens goes back where it was left, unless that is off
	// the screen or over another window or over something drawn under the windows (keepClear); then into the first free
	// place (place). The bar's menu "Windows" lays all the open ones out that way again, or closes them.

	// A window under `menu`, drawn by `draw` while open, `size` when it first opens. The bar holds its menus by name, a
	// menu its windows and switches by name; a title added again replaces what was added under it. Main thread, before or
	// between frames, never from a window's own draw.
	void add(std::string menu, std::string title, std::function<void()> draw, Math::Vec2 size = { 340.f, 170.f });
	// An item of `menu` that is no window of this list: checked while `on`, `set` to the other on a click; `shortcut` is
	// only shown beside it (a window that keeps its own state and key, a mode). As add.
	void addSwitch(std::string menu, std::string label, std::string shortcut, std::function<bool()> on,
		std::function<void(bool)> set);
	// Something `draw` puts over the picture in every ImGui frame, the debug UI up or not (a mode's state, a value just
	// changed), under the name `what`: added again it replaces, with no `draw` it is taken away. Main thread.
	void addOverlay(std::string_view what, std::function<void()> draw);
	// The bar's menus, and the items of one, in the order shown.
	std::vector<std::string> menus();
	std::vector<std::string> items(std::string_view menu);
	// Whether a window is open: closed until opened. Main thread.
	bool isOpen(std::string_view title);
	void setOpen(std::string_view title, bool open);
	// The open windows laid out again in the next frame, each in the first free place in the bar's order, as they keep
	// their sizes (the menu "Windows"). Main thread.
	void arrange();

	// Whether the debug UI is up: the bar, the open windows, and the frame's timings in the corner (FinalPass). Up unless
	// the application says otherwise. Main thread.
	void setShown(bool shown);
	bool shown();
	// Whether one of the windows has the mouse, so that what it does there is theirs and not the application's: none has in
	// a run with no window, which has no debug UI. Main thread.
	bool haveMouse();

	// A rectangle on the screen in the window's pixels, from its top left.
	struct Box {
		float x = 0.f;
		float y = 0.f;
		float width = 0.f;
		float height = 0.f;
	};
	// Something named `what` drawn on the screen under the windows, below the bar (topInset), its box counted from the
	// bar's bottom edge: a window that opens is not put over it. An empty box takes it away. Any thread.
	void keepClear(std::string_view what, Box box);
	// How far down the bar reaches while the debug UI is up, 0 while it is not: what is drawn along the top goes below it.
	// Any thread.
	float topInset();

	// Where a window of `size` goes in `area`, `gap` clear of every box `taken`: the first free place going down the
	// area's left edge, then down each column to the right of a box; no taller than the area. With no place free, down
	// and to the right of the area's corner by three gaps per box taken.
	Box place(Math::Vec2 size, const std::vector<Box>& taken, Box area, float gap);

	// The overlays, and while the debug UI is up the bar and the open windows, in an ImGui frame (ImGuiPass). Main thread.
	void draw();
	// Which windows are open, kept with the current ImGui context's settings: once, after the context is made and before
	// its first frame.
	void keepInIni();
}
