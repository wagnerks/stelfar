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
  any distance as triangles, voxels or impostors, cascaded sun shadows, procedural sky and clouds, transparent surfaces, SSAO, SSR,
  mist, glass, particles, things scattered over the ground, TAA and DLSS.
- **Assets** (`src/assetsModule/`): models through assimp with a cache and levels of detail (meshoptimizer), textures
  compressed to BC7/BC4, textures and meshes streamed within a budget, scenes in JSON.
- **Physics** on Jolt in one world, **audio** on miniaudio with Steam Audio, **network** on enet.
- **Tools**: the runtime bridge (commands to a running program), the ImGui debug UI, `SFE::Params` (tunable numbers),
  code patched while it runs (Windows, MSVC).

## Transparent mesh materials

Attach a regular mesh and a MaterialComponent. A still refracting surface can be set up with

```cpp
SFE::ComponentsModule::MaterialComponent surface;
surface.transparent = true;
surface.fragmentShader = "shaders/transmission.fs";
surface.ior = 1.333f;
surface.tint = { 0.62f, 0.86f, 0.93f };
surface.opacity = 0.5f;
surface.castsShadow = false;
```

The shader estimates the path to the opaque scene hit, bends the image and mixes in the environment by Fresnel.
Tint gives linear transmission per metre at unit opacity. Opacity scales optical thickness. A background pixel
has no measured path. Closed meshes can set `solidGlass` to draw only their nearest face.
The material works without a sky. Geometry displacement and volume shading are separate effects.

A custom fragment shader includes `sfe.glsl`, `sfe_material.glsl`, then `sfe_transparent.glsl`.
Set 0 provides the colour at the start of the layer at binding 6
(`sceneCopy`) and the opaque depth snapshot at 12 (`sceneDepth`, 1 for the background). The live depth
attachment is reserved for depth testing and writes. Output premultiplied colour, with alpha 1 when the
shader has already composited the background. The pass name and GPU list are now `Transparent`.

Shader groups sort their own instances back to front and share the same colour snapshot. Overlapping groups
do not refract each other. The mesh pass runs after Media. Applications can draw other surfaces at a different
point in the frame with the same TransparentLayer inputs. Each layer captures its own colour in the shared scratch target.

Use PassList::frameInputs to snapshot application data on the main thread before the renderer evaluates feature
predicates. A callback may scale RenderData::exposure or fill RenderData::ambient for this frame; both start neutral each frame.

## Participating media

Place a MediumComponent alongside a TransformComponent in the entity's Properties. For example, a
spherical shell centred on the transform, with distances in world metres, can use this fragment.

    "MediumComponent": {
        "shape": "shell", "radius": 25, "inner_radius": 18, "density": 1,
        "scattering": 0.03, "absorption": 0.01,
        "color": [0.85, 0.92, 1.0], "anisotropy": 0.45
    }

A shell is even between inner_radius and radius (zero for a solid sphere). A layer (the default) is
everything on the side of the plane through the transform's origin that its local +Y points to,
falling to 1/e density over scale_height metres away from it, even with a scale_height of zero. A box
is the transform's unit cube, scaled and turned with it, even. noise_scale (metres across its
pattern), noise_strength (0..1) and noise_velocity (metres a second) vary the density. Density
multiplies both coefficients (inverse metres). Anisotropy controls the Henyey-Greenstein phase
function, with zero for isotropic scattering. The first 16 active volumes in ECS order are rendered.
The shader clips each to opaque depth and mixes their contributions by optical depth. This
approximates overlapping media and does not resolve the ordering of differently coloured layers.

Media works without an environment. VolumeLight optionally prepares a reduced resolution grid of
shadowed directional scattering. Media combines the grid and all layers in one full-resolution draw
before Transparent, so refractive meshes sample the lit background. Turning off volumetric skips the
grid and leaves the other media active.

## Lights, environment, media and fields

What the engine knows of a world is physical primitives; a sky, a lake or a planet's air is the application's, built of
them (docs/primitives.md):

- Directional lights are `LightSourceComponent`s of type `directional` on entities with a transform, shining along the
  transform's forward. The brightest is the key light: the cascaded shadows are cast from it, a light's
  `shadow_strength` saying how dark. The others light the scene unshadowed. The engine makes no light of its own.
- The environment is the light from every direction at once: `Render::Environment::set(radiance)` with a function of
  the direction, baked on the workers into an octahedral map (`sfe_environment.glsl`) that the background
  (`Environment` pass), the ambient light and reflections (`IblBaker`) and the media read. Set it again when it would
  answer otherwise; `clear()` goes back to the studio lighting. An application can `PassList::replace` the
  `Environment` pass to draw a background of its own.
- `MediumComponent` is a layer (the side of a plane its transform's +Y points to, thinning over `scale_height`), a
  shell or a box, with an optional noise over its density. `Media` lights every medium by every directional light and
  the environment; `sfe_user_medium.glsl` adds an application's own density along a ray.
- `FieldComponent` is a gravity or a wind, uniform or radial. `SFE::Fields::at(role, point)` adds them up,
  `Fields::up(point)` is against the gravity, `Fields::levelWind(point)` the wind across it; the shaders' `wind` uniform
  is the wind at the eye.
- `RenderData::exposure` scales the settings' exposure for the frame; a frame input may set it.

PassList::frameInputs can populate RenderData::ambient each frame. AmbientVolume clips a
world-space point against six local half-spaces. Each plane (x, y, z, w) admits points where
dot(xyz, local) + w is positive. Set an unused plane to (0, 0, 0, 1) with a fade width below one.
Unit normals give fade widths in local metres. The first two attenuation values set the fraction
of ambient light transmitted inside and the width of the boundary fade. AmbientVolumes::add
accepts up to four volumes. Lighting and camera exposure use the lowest transmission at the
point. The separate geometry-based visibility map continues to handle large-scale occlusion.

## Build and link

An application adds the engine with `add_subdirectory`, links `StelForgeEngine` and calls `sfe_stage_app(MyApp)`,
which puts the runtime libraries beside its executable.

Windows (MSVC) is where an application is played. On Linux (GCC 14) the engine builds for tests, servers, runs on the None
backend and pictures drawn by Vulkan with no display (`--capture`; `VK_EXT_headless_surface`), with jsoncpp, assimp, freetype
and GLFW from the system's packages instead of `lib/`, and without what is Windows' only: Steam Audio (sounds are panned),
hot patching, crash reports, video recording, DLSS and Direct3D.

| Option | What it does |
|---|---|
| `SFE_BUILD_ENGINE_TESTS` | adds `engine_tests` (googletest, the None backend, no window, content `engine/bin`) |
| `SFE_BUILD_RHI_TESTS` | adds `rhi_tests`, the RHI's conformance tests on every backend |
| `SFE_DLSS_SDK` | a copy of NVIDIA's DLSS SDK: the RHI is built with DLSS; `SFE_DISABLE_DLSS=1` turns it off for a run |

`bin/` is the engine's own content, searched behind the application's and only read: its shaders and the shader hooks'
empty defaults (`shaders/sfe_user_*.glsl`), nothing else -- fallback material textures and periodic noise maps are
made in code, the overlays' font is built in (`Fonts::kBuiltIn`). The tests' own models and the RHI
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
