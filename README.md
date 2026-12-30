<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/images/stelfar-white.svg">
    <img src="docs/images/stelfar-black.svg" alt="Stelfar Engine" width="320">
  </picture>
</p>

# Stelfar

A C++23 game engine built as a static library: a GPU-driven deferred renderer over Vulkan, Direct3D 12, Direct3D 11 and
OpenGL, a data-oriented ECS, physics, audio and network.

![A chrome samurai in a transparent robe in a wet alley among neon signs at night, drawn by the engine](docs/images/samurai.webp)

| ![A turbofan engine on its stand in a hangar](docs/images/turbine.webp) | ![An hourglass with a heart in it, glass and liquid, on a table in an old hall](docs/images/heartglass.webp) | ![A 1938 sports car on the cobbles of a castle's yard](docs/images/car.webp) |
|---|---|---|

Recorded from the engine, not retouched. The samurai's alley is all models, lit by twelve point lights with shadows and by
an [environment](docs/primitives.md#environment) rendered in Blender from the middle of the same alley and given its walls,
so what is off the screen is mirrored where it hangs; what is on it is mirrored by the engine's screen-space reflections,
blurred by how rough the wet asphalt is. The other three stand each in a place made of one photograph: the environment that
lights it and is mirrored in it, its sun, where it has one, taken out as a directional light, and what is round the model --
the ground is lit as any other surface, so the shadows fall on it. The stand under the turbofan and the table were made for
it. The saturation and the contrast are raised a little by the engine's own numbers. The photographs are from
[Poly Haven](https://polyhaven.com), CC0:
[Hangar Interior](https://polyhaven.com/a/hangar_interior) by Dimitrios Savva and Jarod Guest,
[Old Hall](https://polyhaven.com/a/old_hall) by Sergej Majboroda,
[Furstenstein](https://polyhaven.com/a/furstenstein) by Grzegorz Wronkowski. The models are
other people's work, under
[CC BY 4.0](https://creativecommons.org/licenses/by/4.0/):
[Cyber Samurai](https://sketchfab.com/3d-models/cyber-samurai-26ccafaddb2745ceb56ae5cfc65bfed5) by KhoaMinh
(its eyes made brighter and bluer, its robe given a clear coat and a thickness, its skirt made wet and lighter),
[Turbine | Turbofan Engine](https://sketchfab.com/3d-models/turbine-turbofan-engine-349790f8fdbe4d82bbd04240d8c9a5fb) by
blenderbirb, [The Steampunk Heartglass](https://sketchfab.com/3d-models/the-steampunk-heartglass-fbx-341229405f3a4da8aef5fd43c3b8cdfa)
by RomarovArt (its three glass balls made a mesh each), [ZIS-101A Sport (1938)](https://sketchfab.com/3d-models/zis-101a-sport-1938-a361c0f7b7e041fc8f3437a5cbec681a)
by Comrade1280 (its ground plane left out). The alley is put together of
[Japanese street at night](https://sketchfab.com/3d-models/japanese-street-at-night-fb1bdcd71a5544d699379d2d13dd1171) by
AFX/CGMotion 3DModel Maker (its far wall taken away, its ground and walls made wet),
[Cyberpunk Noodle Kiosk](https://sketchfab.com/3d-models/cyberpunk-noodle-kiosk-environment-prop-443d2448daf441ffa7cfdcce8169610e)
by Marina Belov,
[Cyberpunk station](https://sketchfab.com/3d-models/cyberpunk-station-36a716f3ce0c47f2a37a424789414b90) by
Daniel.Orlando.Tapia (its walls made dark),
[Game Ready Japanese Small Vertical Neon Sign](https://sketchfab.com/3d-models/game-ready-japanese-small-vertical-neon-sign-5849c107ecb7472bb1eef028f5b97f0d)
by Alex Bes and
[Japanese Neon Street Sign](https://sketchfab.com/3d-models/japanese-neon-street-sign-c91524e74c8c463ca3ddf71bc73911db) by
Jackmcm (both in several colours), the glow of them all set anew; the neon tubes on the walls and the towers behind were
made for it.

It is a library in the full sense. It has no editor project to open and no main loop that takes your program over, and it
knows nothing of any game: your application makes the window, picks the engine's systems and render passes it wants, puts
its own among them and brings its own content.

> **A personal project in active work.** Interfaces change without notice and there are no releases. It is developed
> together with a game that runs on it, so what that game needs gets the attention.

## What it does

**Rendering**
- Culling and levels of detail worked out on the GPU; models drawn at any distance as triangles, then voxels or impostors.
- Cascaded sun shadows, SSAO, SSR, contact GI, image-based light from an environment you give as a function or as an
  `.hdr` photograph.
- Glow round what is brighter than white, automatic exposure, AgX tonemapping and a grade.
- Fog, haze and light shafts in volumes of media; refracting glass and water; particles, liquid drops, decals, fur.
- Grass and plants scattered over a heightfield.
- TAA, with a render smaller than the window drawn up to it by the engine's own resolve or by DLSS.
- Passes of dispatches alone can run on the graphics card's compute queue beside the drawing (Vulkan, Direct3D 12).
- The backend can be changed while the program runs. Shaders are written once, in GLSL, and compiled at run time.

**Everything else**
- An ECS of its own, [ecss](https://github.com/wagnerks/ecss), with systems run in the frame or at a rate of their own.
- Physics on Jolt, audio on miniaudio with Steam Audio, network on ENet.
- Models through assimp (glTF, FBX and others) with a cache; textures and meshes streamed within a memory budget.
- Scenes in JSON, with components of your own, one changed for another while the program runs.

**For the developer**
- C++ patched into the running program, its world kept (Windows, MSVC).
- Numbers registered in code and tuned live in a debug window; a profiler and views of single passes.
- A bridge that takes commands from outside: scripts can drive a running program, take pictures, read its state.
- A backend that draws nothing, for tests and bots.

## Requirements

- Windows 10 or 11, Visual Studio 2022 (MSVC, the Windows SDK).
- CMake 3.28 or newer.
- The Vulkan SDK, or Python 3: without the SDK, Vulkan's loader and shaderc are downloaded and built from source, which
  makes the first build noticeably longer.
- Optional: a copy of [NVIDIA's DLSS SDK](https://github.com/NVIDIA/DLSS).

That is for an application to be played. On Linux (GCC 14) the engine builds for tests, servers, runs on the None backend
and pictures drawn by Vulkan with no display (`--capture`; `VK_EXT_headless_surface`). There jsoncpp, assimp, freetype and
GLFW come from the system's packages instead of `lib/`, and what is Windows' only is left out: Steam Audio (sounds are
panned), hot patching, crash reports, video recording, DLSS and Direct3D.

## Getting started

An application that shows a lit cube you can fly round: four files, with the engine beside them.

```
Hello/
  CMakeLists.txt
  main.cpp
  content/
    scenes/hello.json
    models/cube.fbx      any model; this one is engine/tests/assets/models/cube.fbx
  engine/                this repository
```

```
git clone --recursive https://github.com/wagnerks/stelfar.git engine
```

**CMakeLists.txt**

```cmake
cmake_minimum_required(VERSION 3.28)
project(Hello)

set(SFE_STAGE_ROOT "${CMAKE_SOURCE_DIR}/out") # out/Hello/<configuration>/Hello.exe
add_subdirectory(engine)

add_executable(Hello main.cpp)
target_link_libraries(Hello PRIVATE Stelfar)
set_target_properties(Hello PROPERTIES CXX_STANDARD 23)
sfe_stage_app(Hello)
```

**main.cpp**

```cpp
#include <GLFW/glfw3.h>

#include "core/DefaultSystems.h"
#include "core/Engine.h"
#include "core/NativeLibraries.h"
#include "renderModule/PassList.h"
#include "runtime/RunOptions.h"

int main(int argc, char** argv) {
	SFE::NativeLibraries::init(); // the libraries sfe_stage_app put beside the executable
	// The engine's flags, --backend vulkan or --max-fps 60 among them (docs/assembly.md).
	const auto options = SFE::RunOptions::fromCommandLine(argc, argv);
	if (!options.ok) {
		return 1;
	}
	// The application's content is searched first, the engine's own behind it.
	options.apply([](const std::filesystem::path& content) { return content / ".." / "engine" / "bin"; });

	if (!glfwInit()) {
		return 1;
	}
	auto* engine = SFE::Engine::instance();
	engine->init(options.engineConfig());
	if (!engine->createWindow(1280, 720, nullptr, "Hello")) {
		return 1;
	}
	engine->setPresentToScreen(true); // shown in the window, and closed with it
	engine->initThread();

	SFE::Modules::addSceneCore();
	SFE::Modules::addCamera();
	SFE::Modules::addFreeCamera(); // WASD, the right mouse button to look round, the wheel for its speed
	SFE::Modules::addRenderer(SFE::Render::defaultPasses());
	SFE::Modules::addPhysics();
	SFE::Modules::schedule();
	SFE::Modules::loadScene("scenes/hello.json");
	options.placeCamera();

	engine->start();
	while (engine->isAlive()) {
		engine->update();
	}
	SFE::Engine::terminate();
	glfwTerminate();
}
```

**content/scenes/hello.json**

```json
{
    "id": "hello",
    "Children": [
        {
            "id": "cube",
            "Properties": {
                "TransformComponent": { "Pos": [0, 1, 0], "Rotate": [0, 30, 0], "Scale": [0.01, 0.01, 0.01] },
                "ModelComponent": { "ModelPath": "models/cube.fbx" }
            }
        },
        {
            "id": "sun",
            "Properties": {
                "TransformComponent": { "Pos": [0, 0, 0], "Rotate": [-50, 30, 0], "Scale": [1, 1, 1] },
                "LightSourceComponent": { "type": "directional", "color": [1, 0.95, 0.85], "intensity": 3 }
            }
        }
    ]
}
```

Build and run:

```
cmake -S . -B build -G "Visual Studio 17 2022"
cmake --build build --config Release --parallel --target Hello
out\Hello\Release\Hello.exe
```

W, A, S, D, Space and Ctrl fly the camera, the right or the middle mouse button held turns it, the wheel makes it faster or slower, Shift much faster. `--backend d3d12` (or `d3d11`, `opengl`,
`vulkan`) picks another backend; Vulkan is the default. The bar at the top opens the debug windows, F2 the profiler.
Lengths are metres: this cube's file is in centimetres, hence its scale of 0.01.

### Something better than a cube

Download the samurai above as glTF, unpack it into `content/models/samurai/` and change the cube's entry in the scene:

```json
"TransformComponent": { "Pos": [0.5, 0, 3.1], "Rotate": [0, -35, 0], "Scale": [1, 1, 1] },
"ModelComponent": { "ModelPath": "models/samurai/scene.gltf" }
```

Chrome shows what is round it, so give it something to mirror. In `main.cpp`, after `initThread()`, with `<algorithm>`,
`<cmath>` and `renderModule/Environment.h` included:

```cpp
	// The light from all round: a dim room behind the eye, a soft lamp overhead, a cool one on the left, a warm one on the right.
	SFE::Render::Environment::set([](const SFE::Math::Vec3& dir) {
		const auto lamp = [](const float towards, const float narrow) { return std::pow(std::max(towards, 0.f), narrow); };
		const float room = 0.05f + 0.2f * lamp(dir.z, 1.f), top = 1.2f * lamp(dir.y, 6.f);
		const float cool = lamp(-dir.x, 16.f), warm = lamp(dir.x, 16.f);
		return SFE::Math::Vec3{ room + top + 1.2f * cool + 2.4f * warm, room + top + 1.6f * cool + 1.8f * warm,
			room + top + 2.2f * cool + 1.2f * warm };
	});
```

From here: [docs/assembly.md](docs/assembly.md) goes through the start step by step with all the flags, and
[docs/extending.md](docs/extending.md) lists every way to add your own: systems, components, passes, shader hooks,
materials, bridge commands, debug windows.

## Build options

| Option | What it does |
|---|---|
| `SFE_STAGE_ROOT` | where executables and the libraries they need are put: `<root>/<target>/<configuration>/` |
| `SFE_DLSS_SDK` | the folder of the DLSS SDK; the engine is built without DLSS when empty. `SFE_DISABLE_DLSS=1` in the environment turns it off for a run |
| `SFE_BUILD_ENGINE_TESTS` | adds `engine_tests`: the engine with no window and no GPU |
| `SFE_BUILD_RHI_TESTS` | adds `rhi_tests`: the graphics backends against each other, which needs a GPU |

## Layout

| Folder | What is in it |
|---|---|
| `src/` | the engine: ECS and core, renderer, assets, physics, audio, network, debug windows |
| `rhi/` | the render hardware interface and its backends, a library of its own that includes nothing of the engine's |
| `bin/shaders/` | the engine's shaders, and `sfe_user_*.glsl`, the empty hooks an application puts its own in place of |
| `tests/` | the tests and their content |
| `tools/` | `shader_cost`: what each shader costs by a card's driver, with no card in the machine (Linux, `--target shader_cost`) |
| `docs/` | the documentation |
| `lib/`, `src/submodules/` | third-party libraries |

A file of the same path in the application's content stands in for the engine's, shaders included.

## Documentation

| | |
|---|---|
| [assembly.md](docs/assembly.md) | putting an application together, in order, and the command line |
| [extending.md](docs/extending.md) | everything an application can add, and through what |
| [overview.md](docs/overview.md) | what is in the engine, in detail |
| [primitives.md](docs/primitives.md) | what the engine knows of a world: lights, environment, media, fields, particles |
| [transparent.md](docs/transparent.md) | glass, water and transparent shaders of your own |
| [gpu-memory.md](docs/gpu-memory.md) | what the engine holds on the graphics card, how to see it, how large a buffer is made |
| [media.md](docs/media.md) | fog, smoke and volumes that keep ambient light out |
| [scatter.md](docs/scatter.md) | grass and plants over the ground |
| [far-copies.md](docs/far-copies.md) | many copies drawn at any distance: voxels, impostors |
| [textures-streamed.md](docs/textures-streamed.md), [meshes-streamed.md](docs/meshes-streamed.md) | streaming within a budget |
| [hot-patch.md](docs/hot-patch.md) | code patched while it runs |
| [backend-change.md](docs/backend-change.md), [device-lost.md](docs/device-lost.md) | the backend changed on the fly, and a lost graphics device |

## Licence

The engine's code is under the [MIT licence](LICENSE): use it in anything, closed and sold too, and keep the notice. The name
Stelfar and its logo are not part of that: they are Kirill Wagner's.

Jolt Physics, assimp, meshoptimizer, miniaudio, Steam Audio, ENet, GLFW, glad, Dear ImGui, FreeType, JsonCpp, stb, bc7enc,
Vulkan Memory Allocator, shaderc, SPIRV-Cross and the rest it is built with are each under their own licence:
[THIRD_PARTY.md](THIRD_PARTY.md).
