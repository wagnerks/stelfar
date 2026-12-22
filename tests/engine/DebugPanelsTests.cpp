#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "debugModule/DebugPanels.h"
#include "imgui.h"
#include "imgui_internal.h"

namespace SFE::EngineTests {
	using DebugPanels::Box;

	namespace {
		// A screen of 1280 by 720 under a bar 20 high, 8 clear of the edges.
		constexpr float kGap = 8.f;
		constexpr Box kArea{ kGap, 20.f + kGap, 1280.f - 2.f * kGap, 720.f - 20.f - 2.f * kGap };

		void expectBox(const Box& box, const Box& expected) {
			EXPECT_FLOAT_EQ(box.x, expected.x);
			EXPECT_FLOAT_EQ(box.y, expected.y);
			EXPECT_FLOAT_EQ(box.width, expected.width);
			EXPECT_FLOAT_EQ(box.height, expected.height);
		}

		bool overlap(const Box& a, const Box& b) {
			return a.x < b.x + b.width && b.x < a.x + a.width && a.y < b.y + b.height && b.y < a.y + a.height;
		}

		bool inside(const Box& box, const Box& area) {
			return box.x >= area.x && box.y >= area.y && box.x + box.width <= area.x + area.width
				&& box.y + box.height <= area.y + area.height;
		}

		// An ImGui context of its own, current while it lives, with no file of settings.
		class Context {
		public:
			Context() : mRestore(ImGui::GetCurrentContext()), mContext(ImGui::CreateContext()) {
				ImGui::SetCurrentContext(mContext);
				auto& io = ImGui::GetIO();
				io.IniFilename = nullptr;
				io.DisplaySize = ImVec2(1280.f, 720.f);
				io.DeltaTime = 1.f / 60.f;
				io.Fonts->Build();
			}
			~Context() {
				ImGui::DestroyContext(mContext);
				ImGui::SetCurrentContext(mRestore);
			}
			Context(const Context&) = delete;
			Context& operator=(const Context&) = delete;

		private:
			ImGuiContext* mRestore;
			ImGuiContext* mContext;
		};
	}

	// The first window goes to the area's top left corner, the next under it.
	TEST(DebugPanels, PlacesWindowsDownTheLeftEdgeFirst) {
		const Box first = DebugPanels::place({ 300.f, 200.f }, {}, kArea, kGap);
		expectBox(first, { kArea.x, kArea.y, 300.f, 200.f });
		const Box second = DebugPanels::place({ 340.f, 170.f }, { first }, kArea, kGap);
		expectBox(second, { kArea.x, first.y + first.height + kGap, 340.f, 170.f });
	}

	// A window that no longer fits under the column goes to the top of the next, right of the first window it would
	// cover there; a lower and wider one is no matter while it stays clear of it.
	TEST(DebugPanels, StartsANewColumnWhenOneIsFull) {
		const std::vector<Box> column{ { kArea.x, kArea.y, 300.f, 400.f }, { kArea.x, kArea.y + 408.f, 380.f, 250.f } };
		const Box box = DebugPanels::place({ 300.f, 300.f }, column, kArea, kGap);
		expectBox(box, { kArea.x + 300.f + kGap, kArea.y, 300.f, 300.f });
		// Taller, it would reach the wider one below: right of that.
		const Box tall = DebugPanels::place({ 300.f, 500.f }, column, kArea, kGap);
		expectBox(tall, { kArea.x + 380.f + kGap, kArea.y, 300.f, 500.f });
	}

	// What is drawn under the windows (the frame's timings in the corner) is gone round, as any window.
	TEST(DebugPanels, KeepsClearOfWhatIsDrawnUnder) {
		const Box timings{ 12.f, 32.f, 700.f, 258.f };
		const Box box = DebugPanels::place({ 380.f, 300.f }, { timings }, kArea, kGap);
		expectBox(box, { kArea.x, timings.y + timings.height + kGap, 380.f, 300.f });
		EXPECT_FALSE(overlap(box, timings));
	}

	// A window taller than the screen is cut to it.
	TEST(DebugPanels, NoWindowIsTallerThanTheArea) {
		const Box box = DebugPanels::place({ 380.f, 2000.f }, {}, kArea, kGap);
		expectBox(box, { kArea.x, kArea.y, 380.f, kArea.height });
	}

	// With no place free the window still opens on the screen, its corner off the corner of what is there.
	TEST(DebugPanels, OpensOnTheScreenWithNoPlaceFree) {
		const std::vector<Box> full{ kArea };
		const Box first = DebugPanels::place({ 300.f, 200.f }, full, kArea, kGap);
		EXPECT_TRUE(inside(first, kArea));
		EXPECT_GT(first.x, kArea.x);
		EXPECT_GT(first.y, kArea.y);
	}

	// Menus go by name, a menu's windows and switches together by name; a title added again moves to its new menu.
	TEST(DebugPanels, MenusAndTheirItemsGoByName) {
		const auto nothing = [] {};
		DebugPanels::add("Test menu B", "Zeta", nothing);
		DebugPanels::add("Test menu A", "Beta", nothing);
		DebugPanels::add("Test menu B", "Alpha", nothing);
		DebugPanels::addSwitch("Test menu B", "Middle", "F9", [] { return false; }, [](bool) {});
		// One that draws nothing is no window.
		DebugPanels::add("Test menu B", "Empty", {});

		std::vector<std::string> ours;
		for (const auto& menu : DebugPanels::menus()) {
			if (menu.starts_with("Test menu")) {
				ours.push_back(menu);
			}
		}
		EXPECT_EQ(ours, (std::vector<std::string>{ "Test menu A", "Test menu B" }));
		EXPECT_EQ(DebugPanels::items("Test menu B"), (std::vector<std::string>{ "Alpha", "Middle", "Zeta" }));

		DebugPanels::add("Test menu A", "Alpha", nothing);
		EXPECT_EQ(DebugPanels::items("Test menu A"), (std::vector<std::string>{ "Alpha", "Beta" }));
		EXPECT_EQ(DebugPanels::items("Test menu B"), (std::vector<std::string>{ "Middle", "Zeta" }));
	}

	// A window is closed until opened.
	TEST(DebugPanels, WindowsAreClosedUntilOpened) {
		EXPECT_FALSE(DebugPanels::isOpen("A window never opened"));
		DebugPanels::setOpen("A window opened once", true);
		EXPECT_TRUE(DebugPanels::isOpen("A window opened once"));
		DebugPanels::setOpen("A window opened once", false);
		EXPECT_FALSE(DebugPanels::isOpen("A window opened once"));
	}

	// Which windows are open is read with the context's settings and written with them.
	TEST(DebugPanels, OpenWindowsAreKeptWithTheSettings) {
		Context context;
		DebugPanels::keepInIni();
		ImGui::LoadIniSettingsFromMemory("[DebugPanels][A window left open]\nOpen=1\n\n[DebugPanels][A window left shut]\nOpen=0\n");
		EXPECT_TRUE(DebugPanels::isOpen("A window left open"));
		EXPECT_FALSE(DebugPanels::isOpen("A window left shut"));

		DebugPanels::setOpen("A window opened now", true);
		const std::string written = ImGui::SaveIniSettingsToMemory();
		EXPECT_NE(written.find("[DebugPanels][A window opened now]\nOpen=1\n"), std::string::npos);
		EXPECT_NE(written.find("[DebugPanels][A window left open]\nOpen=1\n"), std::string::npos);
		EXPECT_EQ(written.find("A window left shut"), std::string::npos);

		DebugPanels::setOpen("A window left open", false);
		DebugPanels::setOpen("A window opened now", false);
	}

	// Windows opened together in a frame go each to its own place below the bar, clear of what is drawn under them (its box
	// counted from under the bar).
	TEST(DebugPanels, WindowsOpenedTogetherDoNotOverlap) {
		Context context;
		const std::vector<std::string> titles{ "Laid out A", "Laid out B", "Laid out C", "Laid out D" };
		for (const auto& title : titles) {
			DebugPanels::add("Test layout", title, [] { ImGui::TextUnformatted("text"); }, { 380.f, 260.f });
			DebugPanels::setOpen(title, true);
		}
		DebugPanels::keepClear("test timings", { 12.f, 12.f, 700.f, 258.f });
		DebugPanels::setShown(true);
		for (int frame = 0; frame < 3; ++frame) {
			ImGui::NewFrame();
			DebugPanels::draw();
			ImGui::Render();
		}
		EXPECT_GT(DebugPanels::topInset(), 0.f);
		const Box timings{ 12.f, 12.f + DebugPanels::topInset(), 700.f, 258.f };

		std::vector<Box> boxes;
		for (const auto& title : titles) {
			const ImGuiWindow* window = ImGui::FindWindowByName(title.c_str());
			ASSERT_NE(window, nullptr) << title;
			boxes.push_back({ window->Pos.x, window->Pos.y, window->Size.x, window->Size.y });
		}
		for (size_t i = 0; i < boxes.size(); ++i) {
			EXPECT_GE(boxes[i].y, DebugPanels::topInset()) << titles[i];
			EXPECT_LE(boxes[i].x + boxes[i].width, 1280.f) << titles[i];
			EXPECT_LE(boxes[i].y + boxes[i].height, 720.f) << titles[i];
			EXPECT_FALSE(overlap(boxes[i], timings)) << titles[i];
			for (size_t j = i + 1; j < boxes.size(); ++j) {
				EXPECT_FALSE(overlap(boxes[i], boxes[j])) << titles[i] << " and " << titles[j];
			}
		}

		// Closed, then opened again where it was: it goes back there.
		DebugPanels::setOpen(titles[1], false);
		ImGui::NewFrame();
		DebugPanels::draw();
		ImGui::Render();
		DebugPanels::setOpen(titles[1], true);
		for (int frame = 0; frame < 2; ++frame) {
			ImGui::NewFrame();
			DebugPanels::draw();
			ImGui::Render();
		}
		const ImGuiWindow* again = ImGui::FindWindowByName(titles[1].c_str());
		EXPECT_FLOAT_EQ(again->Pos.x, boxes[1].x);
		EXPECT_FLOAT_EQ(again->Pos.y, boxes[1].y);

		// Dragged over each other, then laid out again: down the left edge under the timings, then the next column, in the
		// bar's order, each as big as it was.
		for (const auto& title : titles) {
			ImGui::SetWindowPos(title.c_str(), ImVec2(600.f, 400.f));
		}
		ImGui::SetWindowSize(titles[2].c_str(), ImVec2(300.f, 200.f));
		DebugPanels::arrange();
		for (int frame = 0; frame < 2; ++frame) {
			ImGui::NewFrame();
			DebugPanels::draw();
			ImGui::Render();
		}
		const float gap = ImGui::GetStyle().WindowPadding.x;
		std::vector<Box> laid;
		for (const auto& title : titles) {
			const ImGuiWindow* window = ImGui::FindWindowByName(title.c_str());
			laid.push_back({ window->Pos.x, window->Pos.y, window->Size.x, window->Size.y });
		}
		EXPECT_FLOAT_EQ(laid[0].x, gap);
		EXPECT_FLOAT_EQ(laid[0].y, timings.y + timings.height + gap);
		EXPECT_FLOAT_EQ(laid[1].x, gap + 380.f + gap);
		EXPECT_FLOAT_EQ(laid[1].y, laid[0].y);
		EXPECT_FLOAT_EQ(laid[2].width, 300.f);
		EXPECT_FLOAT_EQ(laid[2].height, 200.f);
		for (size_t i = 0; i < laid.size(); ++i) {
			EXPECT_FALSE(overlap(laid[i], timings)) << titles[i];
			for (size_t j = i + 1; j < laid.size(); ++j) {
				EXPECT_FALSE(overlap(laid[i], laid[j])) << titles[i] << " and " << titles[j];
			}
		}

		for (const auto& title : titles) {
			DebugPanels::setOpen(title, false);
		}
		DebugPanels::keepClear("test timings", {});
	}
}
