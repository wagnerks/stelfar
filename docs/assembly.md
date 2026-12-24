# Putting the engine together

The engine is a library: it makes no world, no systems and no render passes of its own accord. Whatever runs it -- a
game's `main.cpp`, an editor that runs the engine in its own process -- puts it together on the main thread, in this
order:

0. The command line, if it takes the engine's: `RunOptions::fromCommandLine(argc, argv)` (`runtime/RunOptions.h`)
   chooses the graphics backend and reads the engine's flags -- `--fixed-dt`, `--capture[=]`, `--capture-frame[=]`,
   `--capture-every`, `--capture-count`, `--capture-passes[=]`, `--no-taa`, `--debug-term[=]`, `--number group/name=value`,
   `--content-dir[=]`,
   `--scene`, `--camera`, `--camera-rot`, `--frames`, `--size WxH`, `--max-fps`, `--serve`, `--serve-port`, `--headless`, `--visible`, `--host`,
   `--connect`, `--net-lag`, `--net-jitter`, `--net-loss`, `--players`, `--backend[=]` -- leaving the application's
   own in `rest`, in order. `apply(engineRootFallback)` then sets the roots (step 1) and the numbers held for the run,
   `engineConfig()` gives step 2's config but its numbers file, and `placeCamera()` the camera after the scene. A
   backend that draws nothing runs at 60 frames a second, any other at `EngineConfig::maxFps`'s 600.
1. The roots, before the engine exists: `FileSystem::setRoot` (the application's content, searched first and written
   under) and `FileSystem::setEngineRoot` (`engine/bin`, behind it), and the graphics backend
   (`Render::configureGraphicsBackend`). The application's scene components are registered
   (`PropertiesModule::ComponentRegistry`, `propertiesModule/ComponentSerializer.h`) before any scene is read, and its
   frame data is declared (`Render::UserFrameSet::instance().declare`, `renderModule/UserFrameSet.h`) before the
   renderer is made.
2. `Engine::instance()->init(config)` with an `EngineConfig` (`core/EngineConfig.h`): what the run is, the same to its
   end -- a fixed frame step, the frame cap, a frame capture and where its passes are dumped, the application's numbers
   file (`SFE::Params`; none named, every number stays as the code has it). Once, before `createWindow`: it makes the
   RHI's object for the backend chosen.
3. `glfwInit()`, the application's to call (the None backend has no window and needs none), `createWindow(...)`,
   `Engine::setPresentToScreen(true)` where the picture is for the window (off, as it is until said, the run does not end
   when the window is closed), then `initThread()`: the graphics device, the numbers read, the registry's listeners.
4. The systems, from the bricks of `core/DefaultSystems.h` (`SFE::Modules`), those it wants, in this order:
   `addSceneCore()`, `addCamera()`, `addFreeCamera()` (a free-flying camera, if it wants one), `addRenderer(passes)`,
   `addPhysics()`, `addAudio()`, `addNetwork(settings)`. The renderer draws the list it is given:
   `Render::defaultPasses()` with the application's own passes put in by name (`Render::PassList`,
   `renderModule/PassList.h`; a name not in the list is an error). Then the application's own systems
   (`ECSHandler::systemManager().createSystem<T>(...)`) and the frame's order: `Modules::schedule()` roots the engine's
   systems that were made, and the application puts its own before them
   (`addRootSystemsBefore<PhysicsDrawSystem, ...>()`, or `addTickSystems<...>(rate)`). Scheduling never makes a system;
   a system made with an update of its own but in no schedule is named in `load_times.log`. Then what else it brings:
   bridge commands (`RuntimeBridge::addCommand`), windows in the debug UI (`debugModule/DebugPanels.h`).
5. The scene, `loadScene(path)`: anywhere after `addSceneCore()` and before `start()`, before the systems or after
   them -- the world they make of it is the same, and so is what is drawn. Every engine system and pass goes by one rule
   (`propertiesModule/SceneEvents.h`): it takes what is there when it is made, and is told of every scene loaded after
   (`SceneLoaded`) -- the physics its static colliders, laid in the same order either way, the renderer its sky light
   and its sun -- and an application's own systems and passes go by the same rule. Before anyone is told, every
   transform of the scene stands where the file puts it, the render copy and the component's own matrix both; the
   listeners are told in the order they subscribed, that is the order they were made in, with the scene's entities in
   the order the file lists them, depth first. Loaded after the systems, it is still loaded before the world first
   steps, so the physics lays it in at once and the systems told after the physics already meet its colliders. Upright
   capsules for both physics worlds (`PhysicsSystem::addStaticCapsules`) go after the load when the application's own
   takes must not meet them (loose bodies laid before the trunks stand): given before, the
   physics, told before the application's systems, lays them in with the scene.
6. `Engine::start()`: how the tick systems run (on threads, or stepped from the frame under a fixed step or a capture),
   the input, the engine's own bridge commands after the application's, and the frame limit.
7. `while (engine->isAlive()) engine->update();`, then `Engine::terminate()`. The engine paces the frames itself, with
   the same waiter as the tick systems' (`core/Pacing.h`): while the step is the wall clock's, `update()` ends on a grid
   of 1 / `maxFps` from `start()`, a late frame waiting for nothing and the grid starting again from it; a fixed step or
   a capture is never held back. A run in real time, whatever its limit, waits on the clock -- its frames for the
   limit, its tick systems for their ticks -- so `start()` asks the OS for naps of a millisecond for it
   (`timeBeginPeriod(1)` on Windows); a stepped run asks for nothing. The application adds no wait of its own.

Embedded in an editor, the editor's flags are the bridge's: `RuntimeBridge::setEmbeddedInEditor` and
`setPublishEditorDisplay` (`runtimeBridge/RuntimeBridge.h`); whether the window shows the picture is
`Engine::setPresentToScreen`.

Gone from `Engine.h`, with no stand-in left there: `setScenePath` (now `Modules::loadScene`), `setFixedDeltaTime`,
`setCapturingFrame`, `setCaptureFrame`, `setPassDumpDir` and the frame cap (now `EngineConfig`), `setNetwork` (now
`addNetwork`), `setEmbeddedInEditor`, `isEmbeddedInEditor`, `setPublishEditorDisplay` (now `RuntimeBridge`'s),
`setLightingDebugTerm` and `setTemporalAccumulation` (numbers of `SFE::Params`: `Render::debugView()`,
`GraphicsSettings::taa`), `initRender` (now `start`), `setEscapeCloses` and the window closing on Escape (the
application's to do), `setProceduralSpheres`, `setProceduralRooms` and the demo scenes; besides,
`ECSHandler::initSystems` (now the modules and the application's own calls) and `GameModule` (now `PassList`,
`DebugPanels` and the application's own `createSystem` calls).
