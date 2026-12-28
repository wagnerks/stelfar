#pragma once

#include <functional>
#include <string>
#include <vector>

// The scene a run plays, and another in its place while it runs: the world -- every system and entity, what hears of
// scenes, what files keep of it (core/WorldState.h) -- taken down, and put together anew round the other scene's file,
// the way the first was. The window, the device and what is loaded for them -- models, textures, shaders -- stay, so a
// scene of things already seen comes up in a second or two. The application says once how its world is put together
// (World::build), and the first scene of the run is entered by the same call as every one after.
//
//     SFE::Scenes::World world;
//     world.build = [](const std::string& scene) {
//         SFE::Modules::addSceneCore();
//         ...
//         SFE::Modules::loadScene(scene);
//     };
//     SFE::Scenes::begin(std::move(world), "scenes/first.json");
//     engine->start();
//     ...
//     SFE::Scenes::ask("scenes/second.json");
//
// Asked besides by the bridge's command `scene` and the debug window "Scenes" (the bar's menu "Scene").
namespace SFE::Scenes {
	// A scene to choose, by its file under the content root; what it is called, and the part of the list it is in, for
	// whoever shows the list.
	struct Listed {
		std::string path;
		std::string name;
		std::string group;
	};

	// What the application says of its world. All called on the main thread.
	struct World {
		// The systems made, scheduled and the scene loaded (core/DefaultSystems.h, the application's own among them), what
		// the application adds with them -- commands, debug windows -- added. Called with no system there: as the
		// run begins, and for each scene after.
		std::function<void(const std::string& scene)> build;
		// Why the world cannot be left now, for whoever asked; empty, it can. None: always.
		std::function<std::string()> stays;
		// The world is about to be taken down, whole yet: the last to be written of it.
		std::function<void()> leave;
		// Another scene's world is up (not the run's first), its first frame next.
		std::function<void(const std::string& scene)> entered;
		// The scenes to choose, in the order they are shown; the files of `scenes` that are not among them come after, by
		// their names, in no group.
		std::vector<Listed> scenes;
	};

	// The world built for `scene`: once, before Engine::start. Main thread.
	void begin(World world, const std::string& scene);

	// `scene` in the place of the one that runs, at the start of the next frame; the one that runs begins anew. The last
	// asked before a frame wins. Any thread.
	void ask(std::string scene);
	// The scene that runs: empty before begin.
	std::string current();
	// How the last change went: what came up and how long it took, or why it did not. Empty before the first. Any thread.
	std::string said();
	// Every scene there is to choose (World::scenes).
	std::vector<Listed> listed();

	// The change asked for, made: the engine's, at the start of a frame (Engine::update).
	void frame();
	// The bridge's `scene`: {} the scenes, which runs and how the last change went, as JSON; {"load": path} asks for one.
	std::string command(const std::string& load);
	// The debug window.
	void drawPanel();
}
