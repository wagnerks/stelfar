#include "debugModule/DebugPanels.h"
#include "core/WorldState.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <map>
#include <mutex>
#include <tuple>
#include <utility>

#include "imgui.h"
#include "imgui_internal.h"

namespace SFE::DebugPanels {
	namespace {
		// A window (draw) or a switch (on, set) under a menu.
		struct Item {
			std::string menu;
			std::string title;
			std::function<void()> draw;
			Math::Vec2 size;
			std::string shortcut;
			std::function<bool()> on;
			std::function<void(bool)> set;

			bool window() const {
				return static_cast<bool>(draw);
			}
		};

		struct State {
			// By menu, then by title: the bar's order.
			std::vector<Item> items;
			// Whether each window is open, those the settings named before they were added too.
			std::map<std::string, bool, std::less<>> open;
			// The frame each window was drawn in last: one not drawn the frame before is placed as it opens.
			std::map<std::string, int, std::less<>> drawn;
			// What is drawn over the picture whether the UI is up or not (addOverlay).
			std::map<std::string, std::function<void()>, std::less<>> overlays;
			bool shown = true;
			bool arrange = false;
		};

		State& state() {
			static State s;
			return s;
		}

		std::mutex gClearMutex;
		std::vector<std::pair<std::string, Box>> gClear;
		const WorldState kOfTheWorld(gClear);
		std::atomic<float> gTopInset{ 0.f };

		void insert(Item item) {
			auto& items = state().items;
			std::erase_if(items, [&](const Item& added) { return added.title == item.title; });
			const auto at = std::lower_bound(items.begin(), items.end(), item, [](const Item& a, const Item& b) {
				return std::tie(a.menu, a.title) < std::tie(b.menu, b.title);
			});
			items.insert(at, std::move(item));
		}

		const Item* windowItem(std::string_view title) {
			for (const auto& item : state().items) {
				if (item.window() && item.title == title) {
					return &item;
				}
			}
			return nullptr;
		}

		bool overlaps(const Box& a, const Box& b) {
			return a.x < b.x + b.width && b.x < a.x + a.width && a.y < b.y + b.height && b.y < a.y + a.height;
		}

		bool overlapsAny(const Box& box, const std::vector<Box>& taken) {
			return std::any_of(taken.begin(), taken.end(), [&](const Box& other) { return overlaps(box, other); });
		}

		Box boxOf(const ImGuiWindow& window) {
			return { window.Pos.x, window.Pos.y, window.Size.x, window.Size.y };
		}

		void drawMenus(State& s) {
			// The items in their menus, a menu begun where the items' menu changes.
			const std::string* current = nullptr;
			bool menuOpen = false;
			for (auto& item : s.items) {
				if (!current || item.menu != *current) {
					if (menuOpen) {
						ImGui::EndMenu();
					}
					current = &item.menu;
					menuOpen = ImGui::BeginMenu(item.menu.c_str());
				}
				if (!menuOpen) {
					continue;
				}
				if (item.window()) {
					const bool open = isOpen(item.title);
					if (ImGui::MenuItem(item.title.c_str(), nullptr, open)) {
						setOpen(item.title, !open);
					}
				}
				else {
					const bool on = item.on();
					if (ImGui::MenuItem(item.title.c_str(), item.shortcut.empty() ? nullptr : item.shortcut.c_str(), on)) {
						item.set(!on);
					}
				}
			}
			if (menuOpen) {
				ImGui::EndMenu();
			}
			if (ImGui::BeginMenu("Windows")) {
				if (ImGui::MenuItem("Arrange open windows")) {
					arrange();
				}
				if (ImGui::MenuItem("Close all windows")) {
					for (const auto& item : s.items) {
						if (item.window()) {
							setOpen(item.title, false);
						}
					}
				}
				ImGui::EndMenu();
			}
		}

		// Where `item`'s window opens: as it was left if that is on the screen and over nothing taken, else in the first free
		// place; then taken itself. A docked window opens in its dock.
		void placeWindow(const Item& item, std::vector<Box>& taken, const Box& area, const float gap, const bool arrange) {
			const ImGuiWindow* window = ImGui::FindWindowByName(item.title.c_str());
			const ImGuiWindowSettings* settings = window ? nullptr : ImGui::FindWindowSettingsByID(ImHashStr(item.title.c_str()));
			if ((window && window->DockId != 0) || (settings && settings->DockId != 0)) {
				return;
			}
			Box left;
			if (window) {
				left = { window->Pos.x, window->Pos.y, window->SizeFull.x, window->SizeFull.y };
			}
			else if (settings) {
				left = { static_cast<float>(settings->Pos.x), static_cast<float>(settings->Pos.y), static_cast<float>(settings->Size.x),
					static_cast<float>(settings->Size.y) };
			}
			const bool known = left.width > 0.f && left.height > 0.f;
			const ImVec2 screen = ImGui::GetIO().DisplaySize;
			const bool onScreen = left.x >= 0.f && left.y >= area.y - gap && left.x + left.width <= screen.x
				&& left.y + left.height <= screen.y;
			if (known && !arrange && onScreen && !overlapsAny(left, taken)) {
				taken.push_back(left);
				return;
			}
			const Box box = place(known ? Math::Vec2{ left.width, left.height } : item.size, taken, area, gap);
			ImGui::SetNextWindowPos(ImVec2(box.x, box.y), ImGuiCond_Always);
			ImGui::SetNextWindowSize(ImVec2(box.width, box.height), ImGuiCond_Always);
			taken.push_back(box);
		}

		void drawWindows(State& s, const float inset) {
			const ImGuiContext& g = *ImGui::GetCurrentContext();
			const ImVec2 screen = ImGui::GetIO().DisplaySize;
			const float gap = ImGui::GetStyle().WindowPadding.x;
			const Box area{ gap, inset + gap, screen.x - 2.f * gap, screen.y - inset - 2.f * gap };
			const int frame = ImGui::GetFrameCount();
			const bool arrange = std::exchange(s.arrange, false);
			const auto stays = [&](std::string_view title) {
				const auto drawn = s.drawn.find(title);
				return !arrange && drawn != s.drawn.end() && drawn->second == frame - 1;
			};

			// What a window that opens is not put over: what is drawn under the windows, and every window on the screen
			// the frame before that stays where it is (another's, as the profiler's or a dock's, or one of these left open).
			std::vector<Box> taken;
			{
				std::lock_guard lock(gClearMutex);
				for (const auto& [what, box] : gClear) {
					taken.push_back({ box.x, box.y + inset, box.width, box.height });
				}
			}
			for (const ImGuiWindow* other : g.Windows) {
				if (!other->WasActive || other->IsFallbackWindow || other->DockIsActive || other->RootWindow != other
					|| (other->Flags & (ImGuiWindowFlags_ChildWindow | ImGuiWindowFlags_Tooltip | ImGuiWindowFlags_Popup)) != 0) {
					continue;
				}
				if (windowItem(other->Name) && (!isOpen(other->Name) || !stays(other->Name))) {
					continue;
				}
				taken.push_back(boxOf(*other));
			}

			for (size_t i = 0; i < s.items.size(); ++i) {
				const Item& item = s.items[i];
				if (!item.window() || !isOpen(item.title)) {
					continue;
				}
				if (!stays(item.title)) {
					placeWindow(item, taken, area, gap, arrange);
				}
				s.drawn.insert_or_assign(item.title, frame);
				bool open = true;
				if (ImGui::Begin(item.title.c_str(), &open)) {
					item.draw();
				}
				ImGui::End();
				if (!open) {
					setOpen(item.title, false);
				}
			}
		}
	}

	void add(std::string menu, std::string title, std::function<void()> draw, const Math::Vec2 size) {
		// One that draws nothing is no window.
		if (draw) {
			insert({ std::move(menu), std::move(title), std::move(draw), size, {}, {}, {} });
		}
	}

	void addSwitch(std::string menu, std::string label, std::string shortcut, std::function<bool()> on,
		std::function<void(bool)> set) {
		if (on && set) {
			insert({ std::move(menu), std::move(label), {}, {}, std::move(shortcut), std::move(on), std::move(set) });
		}
	}

	void addOverlay(const std::string_view what, std::function<void()> draw) {
		auto& overlays = state().overlays;
		if (draw) {
			overlays.insert_or_assign(std::string(what), std::move(draw));
		}
		else if (const auto found = overlays.find(what); found != overlays.end()) {
			overlays.erase(found);
		}
	}

	std::vector<std::string> menus() {
		std::vector<std::string> names;
		for (const auto& item : state().items) {
			if (names.empty() || names.back() != item.menu) {
				names.push_back(item.menu);
			}
		}
		return names;
	}

	std::vector<std::string> items(const std::string_view menu) {
		std::vector<std::string> titles;
		for (const auto& item : state().items) {
			if (item.menu == menu) {
				titles.push_back(item.title);
			}
		}
		return titles;
	}

	bool isOpen(const std::string_view title) {
		const auto& open = state().open;
		const auto found = open.find(title);
		return found != open.end() && found->second;
	}

	void setOpen(const std::string_view title, const bool open) {
		auto& kept = state().open;
		const auto found = kept.find(title);
		if (found != kept.end()) {
			found->second = open;
		}
		else {
			kept.emplace(std::string(title), open);
		}
		if (ImGui::GetCurrentContext()) {
			ImGui::MarkIniSettingsDirty();
		}
	}

	void arrange() {
		state().arrange = true;
	}

	void setShown(const bool shown) {
		state().shown = shown;
	}

	bool shown() {
		return state().shown;
	}

	bool haveMouse() {
		return ImGui::GetCurrentContext() && ImGui::GetIO().WantCaptureMouse;
	}

	void keepClear(const std::string_view what, const Box box) {
		std::lock_guard lock(gClearMutex);
		const auto found = std::find_if(gClear.begin(), gClear.end(), [&](const auto& kept) { return kept.first == what; });
		if (box.width <= 0.f || box.height <= 0.f) {
			if (found != gClear.end()) {
				gClear.erase(found);
			}
		}
		else if (found != gClear.end()) {
			found->second = box;
		}
		else {
			gClear.emplace_back(std::string(what), box);
		}
	}

	float topInset() {
		return gTopInset.load(std::memory_order_relaxed);
	}

	Box place(const Math::Vec2 size, const std::vector<Box>& taken, const Box area, const float gap) {
		const float width = (std::min)(size.x, area.width);
		const float height = (std::min)(size.y, area.height);
		std::vector<float> xs{ area.x };
		std::vector<float> ys{ area.y };
		for (const auto& box : taken) {
			xs.push_back(box.x + box.width + gap);
			ys.push_back(box.y + box.height + gap);
		}
		for (auto* edges : { &xs, &ys }) {
			std::sort(edges->begin(), edges->end());
			edges->erase(std::unique(edges->begin(), edges->end()), edges->end());
		}
		for (const float x : xs) {
			if (x < area.x || x + width > area.x + area.width) {
				continue;
			}
			for (const float y : ys) {
				if (y < area.y || y + height > area.y + area.height) {
					continue;
				}
				const Box box{ x, y, width, height };
				if (!overlapsAny(box, taken)) {
					return box;
				}
			}
		}
		const float shift = 3.f * gap * static_cast<float>(taken.size());
		return { area.x + std::fmod(shift, (std::max)(area.width - width, 1.f)),
			area.y + std::fmod(shift, (std::max)(area.height - height, 1.f)), width, height };
	}

	void draw() {
		auto& s = state();
		for (const auto& [what, overlay] : s.overlays) {
			overlay();
		}
		if (!s.shown) {
			gTopInset.store(0.f, std::memory_order_relaxed);
			return;
		}
		// The bar as dark as the windows, and not see-through: the world under it is busy.
		ImVec4 bar = ImGui::GetStyleColorVec4(ImGuiCol_WindowBg);
		bar.w = 1.f;
		ImGui::PushStyleColor(ImGuiCol_MenuBarBg, bar);
		ImGui::PushStyleColor(ImGuiCol_WindowBg, bar);
		float inset = 0.f;
		if (ImGui::BeginMainMenuBar()) {
			inset = ImGui::GetWindowHeight();
			drawMenus(s);
			ImGui::EndMainMenuBar();
		}
		ImGui::PopStyleColor(2);
		gTopInset.store(inset, std::memory_order_relaxed);
		drawWindows(s, inset);
	}

	void keepInIni() {
		if (!ImGui::GetCurrentContext() || ImGui::FindSettingsHandler("DebugPanels")) {
			return;
		}
		ImGuiSettingsHandler handler;
		handler.TypeName = "DebugPanels";
		handler.TypeHash = ImHashStr("DebugPanels");
		handler.ReadOpenFn = [](ImGuiContext*, ImGuiSettingsHandler*, const char* name) -> void* {
			return &state().open[name];
		};
		handler.ReadLineFn = [](ImGuiContext*, ImGuiSettingsHandler*, void* entry, const char* line) {
			constexpr std::string_view kOpen = "Open=";
			const std::string_view text(line);
			int open = 0;
			if (text.starts_with(kOpen) && std::from_chars(text.data() + kOpen.size(), text.data() + text.size(), open).ec == std::errc{}) {
				*static_cast<bool*>(entry) = open != 0;
			}
		};
		handler.WriteAllFn = [](ImGuiContext*, ImGuiSettingsHandler* self, ImGuiTextBuffer* out) {
			for (const auto& [title, open] : state().open) {
				if (open) {
					out->appendf("[%s][%s]\nOpen=1\n\n", self->TypeName, title.c_str());
				}
			}
		};
		ImGui::AddSettingsHandler(&handler);
	}
}
