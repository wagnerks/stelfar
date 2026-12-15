# What is in the engine, in detail

- An ECS with data-oriented storage (`src/submodules/ecss`) and the frame's order of systems (`SystemManager`): root
  systems run in the frame, tick systems at a rate of their own, on threads or stepped from the frame.
- A render hardware interface (`rhi/`, its own library: it includes nothing of the engine's, and `rhi_tests` try it
  alone) with five backends: Vulkan, Direct3D 12, Direct3D 11, OpenGL and None, which draws nothing (tests, bots); the
  backend can be changed while the game runs. Shaders are GLSL, compiled to SPIR-V at run time and cached: Vulkan takes
  it, Direct3D is given HLSL and OpenGL GLSL written back from it.
- A GPU-driven deferred renderer (`renderModule/`, `RenderSystem`): culling and mesh LOD on the GPU, cascaded sun
  shadows, sky light from a procedural sky, SSAO, SSR, water (its wind's waves the same for what floats on it:
  `renderModule/WaterWaves.h`), mist, glass, particles, TAA and the rest of `Render::defaultPasses()`. The temporal
  resolve draws a render made smaller than the window up to it (the render scale), by its own resolve or by the
  device's own upscaler where there is one: DLSS through NVIDIA's NGX under Vulkan (`RenderHardwareInterface::upscaler`,
  `cmdUpscale`, `rhi/Upscale.h`; `Graphics/upscaler`: 0 the own, 1 the device's drawing up, 2 always; `Graphics/upscaler
  model` its model, 0 the device's own pick). It takes the
  render's picture, its reversed depth and every pixel's motion, the sky's by the camera's turn
  (`shaders/upscale_inputs.fs`), and the depth at the picture's size is drawn beside it for what is drawn over it after.
- Assets: models through assimp, with a model cache and mesh LODs (meshoptimizer); textures compressed to BC7, an
  opaque grey one to BC4 (a texture array's layers all alike: a grey one among colour ones as colour), a model's
  streamed level by level as the screen asks for them (textures-streamed.md); scenes in JSON
  (`propertiesModule/`).
- Physics on Jolt in two worlds (`PhysicsSystem`, and `LoosePhysicsSystem` ticked 60 times a second), audio on
  miniaudio with Steam Audio, a network on enet. The audio is heard only while the window is shown: a program run with
  its window hidden (a test, a capture, one served to tools) plays its sounds as ever, silent at the output.
- The runtime bridge (`runtimeBridge/`), through which a running program takes commands, 21 of them the engine's own;
  the ImGui debug UI and its windows; `SFE::Params`, the registry of tunable numbers.
- Code patched while it runs (`hotPatchModule/`, Windows and MSVC): the application's libraries rebuilt, the running
  program links them into itself and goes on with the new code, its world and its statics as they were.

## Build and link, in detail

An application adds the engine with `add_subdirectory`, links `StelForgeEngine` and calls `sfe_stage_app(MyApp)`,
which puts the runtime libraries beside its executable. `SFE_BUILD_ENGINE_TESTS` adds `engine_tests` (googletest: the
engine on the None backend, with no window, reading `engine/bin` and `tests/assets`, writing into the build's folder); `SFE_BUILD_RHI_TESTS` adds the
RHI's conformance tests. `SFE_DLSS_SDK` (or the environment's) names a copy of NVIDIA's DLSS SDK
(github.com/NVIDIA/DLSS): the RHI is built with DLSS and `sfe_stage_app` puts its runtime, `nvngx_dlss.dll`, beside the
executable; without it the engine's own resolve is all there is. `SFE_DISABLE_DLSS=1` leaves it off for a run.
