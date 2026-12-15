# Stellar Forge Engine (STELFORGE ENGINE // SFE)

A C++ game engine as a static library, `StelForgeEngine`, which an application links and puts together itself. The
engine holds no world, no content, no player and no game systems: the application makes the world from its own scene,
chooses the engine's systems and passes, puts its own among them and brings its own content.

## What is in it

- **ECS** with data-oriented storage (`src/submodules/ecss`) and the frame's order of systems (`SystemManager`).
- **RHI** (`rhi/`): its own library, which includes nothing of the engine's and is tested alone (`rhi_tests`). Five
  backends: Vulkan, Direct3D 12, Direct3D 11, OpenGL and None (draws nothing: tests, bots). The backend can be changed
  while the program runs. Shaders are GLSL compiled to SPIR-V at run time and cached; Direct3D is given HLSL and
  OpenGL GLSL written back from it.
- **Renderer** (`src/renderModule/`): GPU-driven and deferred. Culling and levels of detail on the GPU, models drawn at
  any distance as triangles, voxels or impostors, cascaded sun shadows, procedural sky and clouds, water, SSAO, SSR,
  mist, glass, particles, things scattered over the ground, TAA and DLSS.
- **Assets** (`src/assetsModule/`): models through assimp with a cache and levels of detail (meshoptimizer), textures
  compressed to BC7/BC4, textures and meshes streamed within a budget, scenes in JSON.
- **Physics** on Jolt in two worlds, **audio** on miniaudio with Steam Audio, **network** on enet.
- **Tools**: the runtime bridge (commands to a running program), the ImGui debug UI, `SFE::Params` (tunable numbers),
  code patched while it runs (Windows, MSVC).

## Build and link

An application adds the engine with `add_subdirectory`, links `StelForgeEngine` and calls `sfe_stage_app(MyApp)`,
which puts the runtime libraries beside its executable.

| Option | What it does |
|---|---|
| `SFE_BUILD_ENGINE_TESTS` | adds `engine_tests` (googletest, the None backend, no window, content `engine/bin`) |
| `SFE_BUILD_RHI_TESTS` | adds `rhi_tests`, the RHI's conformance tests on every backend |
| `SFE_DLSS_SDK` | a copy of NVIDIA's DLSS SDK: the RHI is built with DLSS; `SFE_DISABLE_DLSS=1` turns it off for a run |

`bin/` is the engine's own content, searched behind the application's and only read: its shaders and the shader hooks'
empty defaults (`shaders/sfe_user_*.glsl`), nothing else -- what a material without a map reads, the sky's and the
water's noise are made in code, the overlays' font is built in (`Fonts::kBuiltIn`). The tests' own models and the RHI
tests' shaders are in `tests/assets/`; whatever a test run writes (caches, compiled shaders, logs) goes into the build's
folder.

## Documents

| Document | What it covers |
|---|---|
| [docs/overview.md](docs/overview.md) | What is in the engine and its build options, in detail |
| [docs/assembly.md](docs/assembly.md) | Putting the engine together: the order an application starts it in |
| [docs/extending.md](docs/extending.md) | Extending the engine: every channel an application adds through (hooks, passes, components, materials, relief, fur, ...) |
| [docs/textures-streamed.md](docs/textures-streamed.md) | Textures streamed level by level within a budget |
| [docs/meshes-streamed.md](docs/meshes-streamed.md) | Meshes' levels of detail streamed within a budget |
| [docs/far-copies.md](docs/far-copies.md) | Copies drawn at any distance: the scene's tree, voxels, impostors, cells |
| [docs/scatter.md](docs/scatter.md) | Things scattered over the ground (grass, plants) |
| [docs/hot-patch.md](docs/hot-patch.md) | Code patched while it runs |
| [docs/backend-change.md](docs/backend-change.md) | The backend changed while it runs (DeviceLife) |
| [docs/device-lost.md](docs/device-lost.md) | When the graphics device is lost |
