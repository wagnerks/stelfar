# Stellar Forge Engine (STELFORGE ENGINE // SFE)

A C++ game engine as a static library, `StelForgeEngine`, which an application links and puts together itself. The
engine holds no world, no content, no player and no game systems: the application makes the world from its own scene,
chooses the engine's systems and passes, puts its own among them and brings its own content.

## What is in it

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
  streamed level by level as the screen asks for them (below, "Textures streamed"); scenes in JSON
  (`propertiesModule/`).
- Physics on Jolt in two worlds (`PhysicsSystem`, and `LoosePhysicsSystem` ticked 60 times a second), audio on
  miniaudio with Steam Audio, a network on enet. The audio is heard only while the window is shown: a program run with
  its window hidden (a test, a capture, one served to tools) plays its sounds as ever, silent at the output.
- The runtime bridge (`runtimeBridge/`), through which a running program takes commands, 21 of them the engine's own;
  the ImGui debug UI and its windows; `SFE::Params`, the registry of tunable numbers.
- Code patched while it runs (`hotPatchModule/`, Windows and MSVC): the application's libraries rebuilt, the running
  program links them into itself and goes on with the new code, its world and its statics as they were.

## Build and link

An application adds the engine with `add_subdirectory`, links `StelForgeEngine` and calls `sfe_stage_app(MyApp)`,
which puts the runtime libraries beside its executable. `SFE_BUILD_ENGINE_TESTS` adds `engine_tests` (googletest: the
engine on the None backend, with no window, its content `STELFORGE_CONTENT=engine/bin`); `SFE_BUILD_RHI_TESTS` adds the
RHI's conformance tests. `SFE_DLSS_SDK` (or the environment's) names a copy of NVIDIA's DLSS SDK
(github.com/NVIDIA/DLSS): the RHI is built with DLSS and `sfe_stage_app` puts its runtime, `nvngx_dlss.dll`, beside the
executable; without it the engine's own resolve is all there is. `SFE_DISABLE_DLSS=1` leaves it off for a run.

# Putting the engine together

The engine is a library: it makes no world, no systems and no render passes of its own accord. Whatever runs it -- a
game's `main.cpp`, an editor that runs the engine in its own process -- puts it together on the main thread, in this
order:

0. The command line, if it takes the engine's: `RunOptions::fromCommandLine(argc, argv)` (`runtime/RunOptions.h`)
   chooses the graphics backend and reads the engine's flags -- `--fixed-dt`, `--capture[=]`, `--capture-frame[=]`,
   `--capture-every`, `--capture-count`, `--capture-passes[=]`, `--no-taa`, `--debug-term[=]`, `--number group/name=value`,
   `--content-dir[=]`,
   `--scene`, `--camera`, `--camera-rot`, `--frames`, `--max-fps`, `--serve`, `--serve-port`, `--headless`, `--visible`, `--host`,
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
3. `createWindow(...)`, then `initThread()`: the graphics device, the numbers read, the registry's listeners.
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

# Extending the engine

What an application adds to the engine goes through the channels below, none of them named after a game's feature. Each
is described in its header.

- **One world rule** (`propertiesModule/SceneEvents.h`): a system or pass takes what is there when it is made, and is
  told of every scene loaded after (`SceneLoaded`). The engine's own go by it, and an application's should too.
- **Placed copies** (`renderModule/GpuScene.h`, `RenderSystem::scene()`): many copies of a model drawn with no entity's
  components -- a forest, a field of stones: `addShape` once (the model's parts, `ModelBinding::meshesOf`), then `place`
  each copy with its transform and a reach, the culls drawing it only within that of the player's camera; `unplace`,
  `movePlaced`, `reshapePlaced`, `setPlacedReach` change it. Whatever stands in past the reach (a picture of it) tests
  the same reach from the same place, so one of the two is drawn in every frame.
- **Files** (`core/FileSystem.h`): two roots. A relative path is read from the application's root first and from the
  engine's (`engine/bin`) behind it, so a file of the same path stands in for the engine's; a shader's `#include "x"`
  is found the same way, as `shaders/x`, and beside the including file only when neither root has it, and taken as a
  preprocessor takes it: each file at its first include that no `#if` round it leaves out. Whatever the
  engine writes -- caches, compiled SPIR-V, captures, `sfe_fatal.log` -- goes under the application's root.
- **Shader hooks**: the files `bin/shaders/sfe_user_*.glsl` are empty defaults, each saying where it is called and what
  the engine does with what it returns; an application puts its own copy under `shaders/` in its root. Surface
  (`sfeUserSurface`, early, and `sfeUserSurfaceLate`); dissolve (`sfeUserDissolveKeeps`, `sfeUserDissolved`: what of a
  dissolving piece stays and in what colour, in the surface and in the shadow passes); glass (`sfeUserGlass`);
  lighting (`sfeUserLitAlbedo`, `sfeUserSunShadow`, `sfeUserAir`); water (`sfeUserWater`, `sfeUserWaterFilm`); mist (`sfeUserMist`);
  ground (`sfeUserGroundOffset`). A G-buffer shader of the application's own that defines `SFE_GBUFFER_DEPTH` or
  `SFE_GBUFFER_STYLE` before it includes `sfe_gbuffer_surface.glsl` gives the surface a depth or a look of its own.
- **Whole numbers in a shader's data**: a whole number a buffer or a struct keeps (an index, flags, a model's number)
  goes in a `uint` or `int` lane of its own, never in a float's bits (`uintBitsToFloat(model | word << 16)`): a small
  one there is a denormal float, its exponent's bits nought, and Direct3D 11's compiler (FXC) takes it for nought and
  folds it away wherever it can tell the bits are small, IEEE strictness or not. The scatter's things lost their models
  so and were all drawn as the first (`SfeScatterPlaced::bits`). A float's own bits put in a word (`floatBitsToUint`, as
  for an atomic max) and read back are a float and stay. `Shaders.NoWholeNumberRidesInAFloat` holds the engine's shaders
  to it.
- **Shader variants and rounds**: a shader's path may name a variant of its file, `shaders/x.fs?NAME=VALUE&FLAG`, each
  item a `#define` put in after the file's `#version` (a name alone is 1); each variant is a program of its own, compiled,
  cached and reloaded by that name. A material's G-buffer shader that has a line `#define SFE_ROUNDS n` is drawn in
  rounds where it is drawn (GeometryPass, `Render::Rounds`), all of the group's draws in one round before the next: first
  its depth alone (the variant `SFE_DEPTH_ROUND`: the shader writes its depth there and returns, no colour), each pixel
  it lays marked in the stencil to be shaded; then each round, `SFE_ROUND` 0 to n-1, drawn where that depth is (the depth
  test, no depth write) and the pixel is marked. No round writes the depth or the stencil: a round leaves a pixel to the
  next by a bit of its own (`sfe_rounds.glsl`: `sfeRoundLeave`, then `discard`; a bit a pixel, a plane a round but the
  last, binding 39 of the frame set, `Rounds::kLeftBinding`, cleared before the first round by `rounds_clear.cs`), and
  before every round but the first those bits are put in the stencil over the whole picture (`rounds_left.fs`,
  `Rounds::leftState`; a stencil bit a round, `Rounds::stencilOf`), the round tested against it. So each pixel is
  shaded by one round, each round declares `layout(early_fragment_tests) in;` and is run on no pixel hidden by what was
  drawn over the depth nor on one another round keeps, and each has only the registers its own pixels need.
  `GeometryPass::shadeGround` draws all the groups' first round, then all their second, each in a render pass of its
  own with a barrier between. (A round that marked the stencil itself could not test early: the mark is made at the
  test, before a discard could take it back. The ground's first round, run on all of its pixels so, shaded a meadow's
  ground under the grass; a second round that worked out again which pixels were its own cost as much as the first's
  weighing of its layers, and one that only read the bits in its own program 0.22 ms in a valley, its registers few
  pixels at once.)
  The ground's rounds after its depth are drawn by the pass `GroundShade`, right after `Geometry` in the engine's list
  (`GroundShadePass`, `GeometryPass::shadeGround`; Params `Geometry` `groundLast`): what an application puts between the
  two and draws into the G-buffer (grass, litter on the ground) lays its depth over the ground's first, and the ground,
  the costliest shader a pixel, is shaded only where they leave it in sight (at 4K a meadow's GPU frame 12.55 -> 12.15
  ms, a valley's 12.36 -> 12.22, a bog's 12.13 -> 11.93).
  A mesh none of whose vertices hangs from a bone (`RenderMeshData::skinned`) is drawn in groups of its own by its
  vertex shaders' `SFE_RIGID` variant (`GpuScene::vertexVariant`), in which `sfe_skin.glsl`'s `kSfeBoneInfluences` is 0:
  a shader that skins bounds its loops over a vertex's bones by it, so the compiler leaves the skin out whole. Kept, it
  holds its registers even where every vertex skips it: the G-buffer's vertex shader took 150 for 94, and 43 KB of code
  for 25, for the rigid meshes, nearly all of a scene (the G-buffer 0.2-0.3 ms the cheaper on a meadow and on a bog, up
  to that in a forest). To weigh a vertex shader's skin, don't cut it out of the skinned meshes too: posed no more, the body seen from
  its own eyes stands over the camera and hides most of the view, which looks like milliseconds saved.
- **Coarse shading**: a G-buffer shader that has a line `#define SFE_COARSE_SHADING` shades a block of pixels at once
  where the frame before was plain enough there, the depth and the tests still each pixel's: one drawn in rounds in its
  rounds, one of one round (`g_buffer_solid.fs`) as it is. Not a shader that cuts pixels out (a `discard` in a block
  takes the whole block) or writes its own depth. GeometryPass makes the rate image before the G-buffer
  (`updateShadingRate`, `shading_rate.cs`, a work group a block: a texel a block
  of 16 x 16, judged from the last frame's picture where each pixel was, by the velocity): a block goes two wide or two
  high where its pixels side by side differ by less than `Render/coarseError` on the mean. `Render/coarseShading` off, or
  a device without VK_KHR_fragment_shading_rate (`SFE_NO_SHADING_RATE=1` leaves it off), shades every pixel alone. A
  pipeline asks for it by `GraphicsPipelineDesc::coarseShading`, in a pass with `RenderPassDesc::shadingRate` and a
  framebuffer with `FramebufferDesc::shadingRate`.
- **Textures written by compute shaders**: a texture made with `TextureUsage::Storage` is bound to a compute shader by a
  `DescriptorType::StorageImage` binding, a level at a time (`DescriptorImageInfo::mipLevel`, no sampler), and read and
  written there by `imageLoad` and `imageStore` (`layout(SFE_SET(0, 2), r8ui) uniform writeonly uimage2D rates;`). The
  dispatch waits for what read that level before it, and whatever reads it after (a shader, a pass's rate image, a copy)
  waits for the dispatch: no barrier is the caller's. Between dispatches it is as any texture: sampled, an attachment.
  On Vulkan the level is in the GENERAL layout for the dispatch alone, as every pass leaves its attachments ready to be
  read; a format the device cannot write in is an error, and the texture is made without it. The RHI's own test of it:
  `ComputeShaderWritesTheLevelItIsGivenAndADrawAfterSamplesIt` (`SFE_BUILD_RHI_TESTS`). The engine's own: the rate
  image (`shading_rate.cs`) and the blur after the AO and the sun's shadow (`Render::BlockBlur`, `block_blur.cs`: a
  tile of texels and the two round it read once into shared memory, each texel's 25 taps taken from there; written with
  each, in green, how far its surface is from the eye, negative on a leaf, which the lighting brings it back to each
  pixel by).
- **Effects by a screen 1080 lines high** (`sfe_lod.glsl`, the same text in C++ as `LodRule`): what is worked out at
  less than the picture's size has as many texels on a 4K frame as on a 1080 one -- the AO and the sky cover's rays
  every second pixel each way, every fourth from 2160 lines (`sfeHalfSizePixels`); the reflections (SSR) the same; the
  sun's shadow over what is drawn every pixel, every second from 2160 lines (`sfeFullSizePixels`); the haze's light a
  ray every 4x4 pixels, 8x8 from 2160 lines. The lighting brings the AO and the shadow back to each pixel from the four
  texels round it on its own surface (`upsampled`, deferred_shading.fs: two gathers, value and depth), from the sixteen
  round where none is (a blade thinner than a texel; four pairs of gathers), and exactly a texel's value where all four
  are alike, so a shadow whole over a pixel stays 1.0 and what the lighting leaves out under it stays out. At 4K, 2026-12-01: the sun's shadow 0.71-0.78 -> 0.22-0.24 ms,
  the haze 0.38 -> 0.17, the reflections 0.30 -> 0.21.
- **Sun cascades that hold only what is near them** (`CascadedShadowPass::firstWhole`, `CsmFrame::firstWhole`): past a
  cascade's near pad (`ShadowCascade::nearPad`, metres along the light from its map's near plane to its slice) every
  shadow is as soft as a shadow gets (the sun's width has spread it to the widest penumbra), so a finer map than one
  that draws that penumbra whole adds nothing to it. Each cascade before the first that does (its filter's least radius
  no wider, drawn every frame) holds only what stands within its near pad: its casters are culled to its own volume and
  clipped at its near plane, not pressed onto it (`cascadeShadowMap_csm.vs`, `_relief.tese`), and the lighting looks
  the rest of the shadow up in the first whole cascade from where that map begins on the way to the sun
  (`sampleBeyond`, sfe_sun_shadow.glsl); a lookup of the sun by one cascade alone (`sfeSunVisible`, the haze) begins
  with it. The game's two finest maps (round the hands and the first 1.5 m, a millimetre or two a texel) drew the crowns
  overhead, each leaf card hundreds of texels across, layer on layer. At 4K, 2026-12-01: the cascades in the forest 2.00 -> 1.57 ms, on the bog 2.55 -> 2.01, looking down at the feet there 1.93 -> 1.59 and 2.37 -> 1.86; the sun's shadow over what is drawn 0.01 more; the GPU frame in the forest 9.35 -> 8.9, on the bog 9.96 -> 9.5, the meadow and the valley as before.
- **Casters by where their shadow falls in the view** (`renderModule/ShadowSweep.h`, `GpuScene::cullShadowCasters`,
  `ShadowCascade::forThisView`): a cascade drawn every frame takes a scene caster only inside the view swept up-light
  -- the view's faces turned up-light and the planes along the light through the edges of it the light grazes
  (`Render::grazedPlanes`), each widened a metre -- which is exactly what can throw a shadow into the view. By the faces
  alone, what stood beside the view up-light of it, its shadow falling past the view's side, was drawn the cascade's
  width across. A pass that draws its own casters is told the same by `ShadowCascade::forThisView` (false in a kept far
  cascade, read again after the view has moved, and in another view's map) and leaves out what it judges: the game's
  grass by where a clump's shadow ends on the ground. `Shadows`/only the view (on; off as before, to compare). At 4K,
  2026-12-02, with the game's grass doing the same: the cascades on the meadow 1.18 -> 1.00 ms, in the valley 0.88 ->
  0.78, the forest 1.62 -> 1.45, the bog 1.89 -> 1.59; the GPU frame 9.83 -> 9.67, 9.54 -> 9.44, 9.02 -> 8.85, 9.25 ->
  8.96. The shadows in still air the same on and off.
- **A mesh's vertices in streams** (`assetsModule/modelModule/VertexStreams.h`, `MeshVaoRegistry`): three vertex
  buffers in the place of one of `Vertex3D`s, packed as they go up -- where it is and what of it is cut out (position,
  both uv sets and the limb it hangs on, 32 bytes: all a shadow or a depth reads, one 32-byte read a vertex), how it is
  turned (normal, tangent, bitangent in signed 16-bit parts, 24) and the bones it hangs from (16-bit ids and weights,
  16); 72 bytes a vertex for 112. `VertexStreams::layout()` is the vertex input of every pipeline that draws the
  registry's meshes, `MeshVaoRegistry::bindVertexBuffers` binds the three. A vertex's colour no longer reaches the GPU:
  no shader read it but for the limb Limbs::attach marks in it, now an attribute of its own (`aLimb`, location 8,
  sfe_wind.glsl's `sfeOnLimb`). At 4K, 2026-12-02: the cascades 0.04-0.06 ms less (forest 1.45 -> 1.39, bog 1.60 ->
  1.54), the G-buffer as before (its vertices are not what it waits on); the forest and the bog in still air the same.
- **Frame data** (`renderModule/UserFrameSet.h`): set 3, bindings 40-63, declared before the renderer is made, each with
  a stand-in (zero or white) until something is published to it, laid out and bound by every pipeline that compiles a
  hook or reads it, a compute one as well (`extend(ComputePipelineDesc&)`: a dispatch that works out from what the
  application publishes what its draws read).
- **Entity words** (`renderModule/EntityUser.h`): eight 32-bit words an entity keeps for the application's shaders
  (`sfe_words.glsl`: `vWords`, `vWordsMore`); word 7 is the writer's kind.
  An entity none reach (no words of its own, and the engine's G-buffer vertex shader, which hands on no others; a
  material's own vertex shader may make its own) is drawn in groups of its own (`DrawGroup::worded`) by its fragment
  shader's `SFE_NO_WORDS` variant (`GpuScene::fragmentVariant`), in which they are constant 0s, so the compiler leaves
  out whatever reads them: an application's code for the kinds it writes otherwise holds its registers for every
  surface, the game's solid surface 96 of them for 80 and 305 KB of code for 28 (the G-buffer 0.3 ms the cheaper in a
  forest). The scene reads an entity again when its words come or go (`EntityUser::takeKindChanges`); Params
  `Geometry` / `wordless` off draws every one by the variant that reads them, to compare.
- **Near fade** (`sfe.glsl`, `sfeNearFaded`): a surface a few centimetres from the eye is dithered away so the camera
  never sees into it. Its discard turns off early-Z for every pixel the shader draws, so only what comes near the camera
  is drawn with it: GpuScene asks the octree each frame for the entities whose boxes lie within a few near planes of the
  camera (`nearFadeEntities`, kept a little longer as the camera goes) and draws them in groups of their own
  (`DrawGroup::nearFade`); the rest by the fragment shader's `SFE_NO_NEAR_FADE` variant, and an entity with no place in
  the octree, which nothing can say is far, keeps it. A wood's solid surfaces drew a quarter faster.
- **Decals** (`renderModule/Decals.h`): pictures laid on a surface and worked into its colour, normal and roughness where
  the surface works those out (`sfe_decals.glsl`). A model's are in the file beside it, `<model>.decals.json`, in its rest
  position, so they ride on the parts they lie on; the world's, for a ground shader to read with `sfeDecals(kSfeWorldDecals, ...)`,
  in the file beside the scene or through the `decal` bridge command. They take bindings 61-63 of the user frame set.
- **Limbs** (`renderModule/Limbs.h`): what of a plant sways in the wind about where it hangs -- a trunk, its branches,
  their twigs, each sprig of leaves -- each with its pivot, its axis, its holder, how far the wind of `kSfeLimbWindRef`
  pushes it, its own beat, a sprig's flutter about its stalk, and where along it it bends (its sag as u^bend). A
  model's are in the file beside it,
  `<model>.limbs`, each vertex naming its limb in its colour (glTF `COLOR_0`, two base-256 digits); the store is binding
  38 of set 0. A vertex shader that defines `SFE_WIND_LIMBS` before `sfe_wind.glsl` turns a vertex about its limb and
  each holder down to the ground (`sfeWindLimbs`, by the rule in `sfe_limbs.glsl`, which `renderModule/LimbRule.h`
  compiles as C++ for the tests): a leaf flutters on its own, swings with its twig, the twig with its branch. A limb's
  three turns (about its stalk, across the wind, with it) are one quaternion, worked out once for the point and its
  normal (`sfeLimbTurn`; the tests hold it to the three turns in turn). Params
  group Wind: `limbs lean`, `limbs pace`, `leaves flutter`, `limbs swing`, `full wind`. How fast the wind moves a
  vertex at the most (`sfeWindLimbsSpeed`): by its own limb's turns at its share of them, as far as it is from the
  pivot and from the stalk, and by its holders' through three sums `Limbs::speedSums` gives each limb at loading (in the
  record's last three floats), of how far its vertices can be from each holder's pivot at their share of its turn; never
  under the walk's own speed (`LimbsTests`), on a birch and a pine a leaf's fastest 1.1-1.2 of it. `g_buffer`'s vertices
  walk last frame's limbs again, for their motion, only where that over the frame comes to Wind/`unseen motion` pixels
  of a screen 1080 lines high (an eighth); the rest move with their pose, their model and the camera alone. At 4K,
  2026-12-01: the solid surfaces on the meadow 0.51 -> 0.44 ms, the G-buffer 2.00 -> 1.93; in the forest 2.57 -> 2.49,
  on the bog 2.15 -> 2.13.
- **Ground patch** (`renderModule/TerrainPatch.h`): the ground drawn dense near the camera, its heights given by a
  producer, the depth it is pressed in by `sfeUserGroundOffset`, and where it is pressed at all by
  `sfeUserGroundPressed` (`sfe_user_ground.glsl`). It is the mesh's own triangles in the square, cut by the tessellation
  (`g_buffer_ground.tesc`) only where something presses the ground about them, into as many pieces as it takes for the
  pressed shape to stray from them by no more than Params `Ground` `patchStrayPixels` on the screen (0.5): its bend read
  along each edge, as finely as `g_buffer_ground.tese` reads it there. Never into pieces under `patchEdgePixels` (8)
  nor finer than the square's spacing; elsewhere drawn as they are. Pixels of a screen 1080 lines high whatever the
  frame's own (`sfeLodPixelsPerUnit`, the levels of detail's rule), as a relief's `edgePixels` are. A piece costs the terrain's shader blocks of four
  pixels along each of its edges: cut to a 5 cm grid all over, the square took twice as long as the mesh over the same
  pixels; on ground nothing has touched it now costs what the mesh does (a meadow's G-buffer 4.5 -> 3.5 ms), and on a
  dirt road rutted all over, cut where its ruts bend rather than wherever pressed, 2.5 -> 1.8 ms (the mesh 1.2).
  Without the device's tessellation, the mesh's triangles pressed in at their corners.
- **Material data** (`componentsModule/MaterialComponent.h`, `assetsModule/modelModule/Material.h`): two user `vec4` a
  material (`user`), four texture slots `USER0`-`USER3`, `dissolve`, and the draw class (`DrawClass`: `Solid`,
  `Cutout`, `Ground`). A system that changes an entity's material or mesh says so with `TasksManager`'s
  `MATERIAL_UPDATED`.
- **Relief** (`SFE::Relief` in `assetsModule/modelModule/Material.h`, `MaterialComponent::relief` and `uvScale`): a
  surface's heights (the `HEIGHT` slot's, binding 17 of the material set, in its red or the channel it names: a ground's
  albedo with its height in alpha is that picture in `HEIGHT` too, read from `a`) drawn `depth` metres deep about `mid`. Parallax occlusion in the G-buffer surface (`sfe_relief.glsl`: the eye's
  ray marched through the heights in up to `steps` steps, the frame taken from the pixel's derivatives of the model's
  own metres, so any mesh's coordinates do), its own shadow towards the sun at `shade` into the velocity target's
  self-shade lane, and with `depthOffset` the depth written where the ray met the heights (`g_buffer_relief.fs`,
  `g_buffer_relief_solid.fs`). With `displace` the mesh itself is cut by tessellation to triangles of `edgePixels` on
  a screen 1080 lines high, whatever the frame's own (`sfeReliefPieceMetres`: a 4K frame cut to its own pixels took four
  times the pieces for the same look; a bog's hummocks 2.3 ms at 4K), and moved by the heights (`g_buffer_relief.tesc`, `.tese`, between `g_buffer.vs` and the surface; its own group,
  `DrawGroup::tessellated`), so its outline is the relief's; past `far` metres the parallax carries it alone. It casts
  the shadow of its relief: the sun's cascades cut and move it alike, by the camera's view (`cascadeShadowMap_relief.*`,
  the caster group's `reliefTexture`); the point lights draw it as it is. Only under the default vertex shader, not the
  ground. `invert` reads the heights the other way up (a depth map). A model gives it in its node's glTF extras
  (`reliefDepth`, `reliefMid`, `reliefSteps`, `reliefShade`, `reliefParallax`, `reliefDepthOffset`, `reliefDisplace`,
  `reliefEdgePixels`, `reliefFar`, `reliefInvert`, `reliefMap` the height map beside it, `uvScale`).
  A model's normal map is read as OpenGL's (green up the picture, against the image's +v), as glTF has it.
  The `materialPreview` bridge command and the debug UI's Material preview window put a ball in front of the camera to
  look a material over on: its maps by file, each with the channels it is read from (`{"file", "channels"}`, the
  window's narrow field beside the file), every number of its relief and its tiling (`debugModule/MaterialPreview.h`).
  An application's own shader may include `sfe_relief.glsl` for the same parallax, shadow and tessellation's cut
  (`sfeReliefEdgeLevel`, `sfeReliefMeshLod`). The tessellation's domain is OpenGL's on both backends (lower left), so a
  shader's `ccw` keeps its patch's winding.
- **Packed maps** (`SFE::MapChannels` in `Material.h`, `MaterialData::channels`): which of its texture's channels a slot
  reads, so one picture packed with several maps fills several slots as it is, no copy made -- a ground's normal's x and
  y, roughness and occlusion in one. One channel for a map of one value (roughness, metalness, specular, occlusion,
  height, fur's length), two for a normal map's x and y, its z made again as the unit vector's out of the surface; none,
  the slot's own way (a normal map's rgb, roughness green, metalness blue, the rest red, as glTF packs them). The
  material table carries them (`SfeMaterial::channels`, `MaterialRules::gBufferChannels`) and the G-buffer reads each map
  so (`sfeChannel`, `sfeNormalTexel` in `sfe_material_table.glsl`; an application's surface hook reading a slot itself
  reads it so too). A model gives them in its node's glTF extras as letters of rgba: `normalChannels`,
  `roughnessChannels`, `metallicChannels`, `specularChannels`, `occlusionChannels`, `reliefChannels`, `furChannels`.
- **Fur** (`SFE::Fur` in `assetsModule/modelModule/Material.h`, `MaterialComponent::fur`): strands over a surface,
  `length` metres at most, drawn as `shells` shells after it (`GeometryPass`: its group's `DrawGroup::furShells`, the
  same instances again, each pushed its shell): `g_buffer_fur.vs` (`g_buffer.vs`'s own code, `sfe_gbuffer_vertex.glsl`,
  with `SFE_GBUFFER_FUR`) raises a shell along the normal and lets it hang down by `droop`, fewer shells further off
  and none past `far` metres; `g_buffer_fur.fs` cuts `density` strands a unit of the first texture coordinates out of
  it, each `thickness` of its cell at its root tapering to its tip, never thinner than a pixel, coloured as the
  albedo under its root and darker down to it by `rootShade`. The `FUR` slot (binding 18, white by default) is how
  long the fur is there, a share of `length` in its red: black where none grows (eyes, nose, hooves). Only under the
  default vertex shader, not the ground. A model gives it in its node's glTF extras (`furLength`, `furShells`,
  `furDensity`, `furThickness`, `furDroop`, `furRootShade`, `furFar`, `furMap` the length map beside it); the
  Material preview's ball takes it too.
- **Skin** (`MaterialComponent::skin`, 0..1): how much of a material is skin. The G-buffer scatters the light under it
  (`sfe_gbuffer_surface.glsl`), each texel as much as it is warm (`sfeSkinSss`: red over green and blue; the eyes, the
  teeth and the brows drawn on the same texture do not), times `skin`, in the normal's length that the lighting and the
  SSS pass read. Nothing else scatters so, whatever its colour: it used to be guessed from the albedo, which took earth,
  mud, bark and wood for skin, orange and waxy. A model gives it in its node's glTF extras (`skin`); an application sets
  it on the materials it knows are skin. A `SUBSURFACE` map still gives its own amount, texel by texel.
- **Heightfield** (`componentsModule/HeightfieldComponent.h`): heights of any producer, which the physics collides with;
  its mesh `AssetsModule::heightfieldModel` and its height `heightfieldHeight` (`assetsModule/modelModule/Terrain.h`).
  Its `shifts` move samples in the drawn mesh alone, x, y and z, and its `diagonals` say how each cell is split:
  texCoords and the height the shader gets are where a vertex is drawn, normals come from the moved neighbours; the
  ground patch takes both from `TerrainPatch::shifts` (RGBA32F, `heightfieldShiftTexels`, set 0 binding 36). Physics and
  `heightfieldHeight` keep the grid. `heightfieldCreases` (`assetsModule/modelModule/HeightfieldCreases.h`) makes them
  for any producer that hands it its height function: where the slope breaks along a line slantwise over the grid (a
  bank's top, a road's edge, a wall's), the nearest vertices go onto the line (under half a cell, the function's height
  there) and the cells along it are split along it, so the line is not drawn in steps a cell long; a crease's samples
  are kept or put back together, as it brings its cells nearer the function or not; Params group Heightfield `crease
  from`, `crease full`, `crease gain`; its version (`heightfieldCreasesVersion`) goes into the key whatever keeps them
  is kept by. The patch cuts the mesh's own triangles, split as each cell is, so a crease along either diagonal stays an
  edge. Moved by more than a cell, a fold falls differently in each row of the grid: what hangs out is a model
  of its own. `g_buffer_ground.vs` hands on no entity's words (0s, `sfe_words.glsl`).
- **Sky** (`componentsModule/SkyComponent.h`): the sun's path is the scene's data -- `latitude`, `declination`, `noon`
  and `ground_albedo`.
- **What stands over the scene** (`SkyCoverPass`, `SkyCoverRaysPass`, Params group "Sky cover"): the sky's light a
  point gets is the share of 18 rays up out of it that leave the map of what stands over the scene, weighed by the
  point's facing. The rule is one, `bin/shaders/sfe_sky_cover.glsl`, C++ and GLSL alike (`SkyCoverRule.h`), and which
  walked rays a pixel weighs is one more, `sfe_sky_cover_rays.glsl`. The rays are walked for every second pixel each
  way, every fourth from 2160 lines (`sfeHalfSizePixels`: as many as on a screen 1080 lines high) (`skyCover.rays`, RGBA32UI, 6 bits a ray) and the lighting weighs the up to four round each pixel that start
  within a metre of it; a pixel with none walks its own (`skyCover.own`), marked first in a depth of the pass's own
  and then walked where the mark passes, so the few such pixels are shaded together and hold up none round them.
- **Passes** (`renderModule/PassList.h`): the renderer draws the list it is given, `Render::defaultPasses()` with the
  application's own put in by name (`insertBefore`, `insertAfter`, `replace`, `disable`, `remove`; a name not in the
  list is an error). An entry has two facts: `on`, whether its pass exists, and `runs`, whether it draws this frame.
  The core has no `on` and always exists (the shadows and the sun, the point lights, the G-buffer and its depth, the
  lighting, Final, the GUI, Debug and ImGui); a feature exists while its setting is on (SSAO, SSS, ContactGI, SSR,
  Volumetric, TAA, DoF) or while the scene has what it draws (a water under a sky, a sky, glass, particles or a drop
  ever let go), and also only while every frame key it `needs` has a giver before it that exists. Asked every frame
  before it is recorded, a feature come on is made and drawn that frame, one gone off is destroyed with all it held and
  the keys it `gives` emptied. The contract of a pass given an `on`: its `on` follows the settings or the scene's
  content, never the frame (a per-frame fact goes in `runs`, or it is made and destroyed at every flip); it holds every
  GPU object it makes through `Render::Held` (`renderModule/Held.h`, a counted handle the last holder of which destroys
  it) and its screen targets from `Render::Resources` by name (`renderModule/RenderResources.h`, one target for every
  pass that asks for the name, freed with its last holder), its own named after its entry (`RenderPass::name()`), so an
  entry's are its own however many entries its class has; it binds no `Params` to its own fields. A pass that casts
  shadows implements `ShadowCasterPass` (`renderModule/renderPasses/RenderPass.h`), and the shadow pass finds it among
  the passes. The bridge command `passes` says which exist and what they hold.
- **Systems** (`core/DefaultSystems.h`, `SFE::Modules`): the engine's systems as bricks the application calls in its
  own order, and the frame's order: `Modules::schedule()` roots the engine's, and the application puts its own before
  them (`addRootSystemsBefore<PhysicsDrawSystem, ...>`) or ticks them at a rate (`addTickSystems<...>(rate)`).
  `FreeCameraController` (`systemsModule/systems/FreeCameraController.h`), made by `addFreeCamera()`, flies the camera
  until whatever takes the camera over turns it off.
- **Numbers** (`core/Params.h`, `SFE::Params`): one registry for the engine's numbers and the application's, by group
  and name, with a range and a help text; one numbers file the application names (`EngineConfig::numbersFile`), read
  before any system is made; a session layer (the bridge's `tweak`, the command line) that is never saved. A reset goes
  back to the file's value, or the code's where the file has none. The engine's code defaults are neutral: a look is
  the file's.
- **What is left to load** (`core/Pending.h`, `SFE::Pending`): a part that loads or makes what the picture needs over
  frames -- in the background, or a share a frame -- tells how much it has left by a `Pending::Source` that lives as long
  as it does, a count it can give cheaply on the main thread, and the frame that count takes in: a part that learns what
  is asked of it frames later -- from what the device's thread recorded and read back, from a plan made every so often --
  says the frame it learnt from (what the device's thread records is stamped with `Pending::drawn()`), one counting as it
  goes on the main thread needs to say none. The engine asks every part at the start of each frame; its own parts are the
  textures' levels on their way, the impostors to make, the far cells to build, the sky and its light to bake, and the
  chunks of scattered things to place; an application adds its own the same way. All a change made on frame F asks for is
  there once every count takes in F and none has any left (`Pending::loadedSince(F)`, F as `Pending::now()` gave it then).
  The bridge's `pending` says it (`takesIn`, `left`, and which part is `behind`); a check moved somewhere waits for that
  rather than a pause, and holds what it does not look at (the hour, the weather), or the sky is baked again as they go by.
- **Bridge commands** (`runtimeBridge/RuntimeBridge.h`): the engine's own are `backend`, `bakeSurface`, `debugTerm`, `decal`,
  `display`, `drawn`, `hotPatch`, `materialPreview`, `meshLods`, `passes`, `pending`, `pixelCost`, `press`, `profile`, `record`,
  `reloadModels`, `reloadScene`, `reloadShaders`, `reloadTextures`, `screenshot`, `setTransform`, `textures` and `tweak`,
  registered in `start()` after the application's (`addCommand`). A name registered twice
  is logged as a warning, and the later one stands.
- **Debug UI** (`debugModule/DebugPanels.h`): a bar of menus along the top of the screen and the windows opened from
  it. The application puts a window under a menu (`add(menu, title, draw, size)`), or an item that is no window of the
  list (`addSwitch`: the profiler, F2); menus go by name, a menu's items by name. Windows are closed until opened, and
  which are open is kept in `imgui.ini` with their places. A window that opens goes where it was left unless that is off
  the screen or over another window or over something drawn under the windows (`keepClear`: the frame's timings); then
  into the first free place down the left edge, then column by column (`place`). The bar's menu "Windows" lays the open
  ones out that way again (`arrange`) or closes them; Shift-drag docks one into another's tabs. Whether the debug UI is up at all:
  `setShown`.
- **Scene components** (`propertiesModule/ComponentSerializer.h`, `ComponentRegistry::add<T>()`): a component a scene
  file may carry, read and saved.
- **LOD** (`renderModule/LodRule.h`): the rule of which level of a mesh's chain is drawn, the text of
  `shaders/sfe_lod.glsl` compiled as C++, for a pass that picks the levels of its own instances on the CPU.
- **Command line** (`runtime/RunOptions.h`): the engine's flags read, the application's own left in order.
- **The moment a frame shows** (`core/Clocks.h`, `Clocks::drawn`): what physics moves, drawn between the steps it
  stamped with the simulation's clock, is drawn at this moment (less a delay of the application's): on by the frame's even
  step, kept within a few milliseconds of the simulation's clock. Taken off the simulation's clock as each frame came,
  it went early or late by the frames' bursts, and what was drawn juddered.
- **A stop for the world** (`core/WorldStop.h`): an application's pause. Asked on the main thread, it comes on as the next
  frame begins: the simulation's clock and the animation clock stand and go on from there, the tick systems are not
  ticked, the main-thread systems run only if they `keepRunning` (the engine's own say so), and the sound stands.
- **Input focus** (`core/InputFocus.h`): all the input to one observer while a menu is up, what the others held told let
  go; or one key claimed by the observer that shares it out.
- **Work on other threads** (`multithreading/Tasks.h`, `SFE::Tasks`): the engine's one set of workers, a thread for each
  core but the main one, for the application's work as for the engine's. `run` a task (High: what the frame or step
  waits for; Normal: wanted soon; Background: loads, bakes, saves, which never take every worker), one started once
  others are over (`run(work, after)`), `async` for a result (`Future`, which waits when it goes, as std::async's),
  `forEach` over a range in place of `std::execution::par`, `runOn(Thread::Main, ...)` for what only the main thread may
  do (GLFW's window). A wait runs other tasks meanwhile, so a task may wait for another; a thread of the application's
  own is not needed for work, only for what must not share the workers (a blocking socket, a clock). Jolt's jobs run on
  them too (`multithreading/JoltJobs.h`).
- **The device's thread** (`renderModule/DeviceThread.h`, `SFE::Render::DeviceThread`): from `Engine::start` on, the GPU
  device is used from a thread of its own, the render thread -- the frame recorded, submitted and shown there, and every
  object the device holds made, filled and let go of there (OpenGL's context is current on it alone). Before the start
  (the load) and after the engine stops, the main thread is it. What the application does with the device outside a pass
  goes through `DeviceThread::run` (done there, waited for) or `post` (queued); a pass's `init`, `prepare`, `render` and
  `resize` run there already. The RHI's objects, on every backend, are made, filled, written and let go of from any
  thread, the device's thread recording meanwhile, nothing waiting for it: asked of the RHI where they are needed, not
  through `DeviceThread` (`RenderHardwareInterface.h`, "Threads"; OpenGL does what other threads ask on the device's
  thread, from the same upload memory; every backend's handles in `rhi/HandlePool.h`, slots that never move, looked
  up without a lock; contents sent with the next list the device's thread submits; a write or a release from another
  thread queued for its next list (`rhi/DeviceMailbox.h`), the device's thread doing what was queued before a write of
  its own). The frames overlap by one: `RenderSystem::update`
  waits for the frame it gave the device's thread last (`waitDeviceFrame`, the profiler's "Wait GPU"), takes all the next one reads and gives it over
  by `post`, and the main thread goes on with the next frame's systems while the device's thread records it (Params
  `Render` / `overlap` off: each frame waited for at once, to measure the two against each other). The world is the
  main thread's: a pass takes what it needs of it (components, systems) in its `gather`, on the main thread while the
  device's thread is idle, into its own members, and its `prepare` and `render` read only those (the debug UI is built
  there too); what it makes on the device of what it gathered, it makes from `gather` through `DeviceThread::run`.
  What the frame reads of the engine is copied as it goes over -- `Engine::publishFrame` (the window's surface, the
  frame's time, the animation clock, `Clocks`), `Render::Atmosphere::takeFrame` (the scene's sky, wind and water), the
  graphics settings (`RenderSystem::graphicsSettings` as Params and the Graphics panel set them, `RenderData::graphics`
  the frame's copy), the channels (`EntityUser::stage`, `UserFrameSet::stage`: what the systems write after goes to the
  next frame; what a pass's `prepare` writes to the block, to its own) -- and the device's thread reads the copies.
  What it writes for the main thread, the frame's timings (`RenderDebugInfo`), the main thread reads in the copy taken
  as it waits (`RenderDebugInfo::shown`). A scene loaded or reloaded and a new display wait for the device's frame
  first. While it records the frame the world is closed to it (`core/WorldGuard.h`): an `ECSHandler` access from it,
  but for `getSystem<RenderSystem>`, is logged to `sfe_fatal.log` with its stack, once a place. A scene listener that
  makes or fills what the device holds subscribes with `PropertiesModule::ToldOn::Device`.

Deliberately not offered, since no second application asks for them: replacing an engine system with a subclass,
rooting systems after the engine's, a `start()` of each system, a table of physics layers an application extends.

## Textures streamed

A model's material texture holds on the device only the levels of its chain the screen asks of it, inside a budget
(`assetsModule/TextureStreaming.h`; the numbers are `SFE::Params` group `Textures`, the budget `budget MiB` in the
application's numbers file). So does a far copy of one (`distantTexture`), within its own levels.

- **How a file is kept.** `TextureHandler::loadTexture` takes a `TextureStorage`: `Raw` (RGBA8 with its chain, the
  default: a mask read as it is drawn, a font), `Compressed` (block compressed, BC7, or BC4 of a grey opaque picture,
  kept in the cache by the file's contents, every level on the device: a pass's atlas, a surface drawn whole) and
  `Streamed` (compressed the same way and streamed: what a model's materials are read as). A picture whose sides are not
  whole 4x4 blocks stays `Raw` whatever is asked.

- **What is read when.** A model's texture is kept block compressed in the cache (`cache/texture_*.bin`, every level)
  and made with its tail alone: the levels no larger than `tail texels`, which are always there. A far copy is kept in a
  cache file of its own, its levels no larger than its `most`, and streamed within them the same way. The finer ones are read
  from the cache on a worker as they are asked for, made a texture there and traded with what the texture's handle holds
  (`RenderHardwareInterface::exchangeTextures`, on every backend): whatever draws with the handle -- a descriptor set,
  a bound material -- draws the new levels from the next frame it records, and the old ones are let go of once no frame
  in flight reads them. Levels no longer asked for go the same way. A level is the first one held only where it is
  whole 4x4 blocks (Direct3D's rule), so a picture whose sides are not multiples of 4 times a power of two streams fewer
  levels, or none.
- **What is asked.** Every few frames (`measure every`) a compute shader over the scene's copies drawn into the G-buffer
  and as glass (`GpuScene::measureNeed`, `shaders/gpu_need.cs`) finds for each material the most pixels a
  unit of its mesh's UV covers at the nearest any of its copies stands: the distance to the copy's box, less how far the
  camera goes in `lead seconds` at its speed, and never under `nearest metres`. It is the same in every direction, so
  turning the camera asks for nothing new. A mesh knows the metres a unit of its UV spans (`GpuMesh::uvMetres`), the
  frame the pixels its metre covers on the picture the surfaces read their maps for: the one drawn, times what the
  temporal resolve draws it up by where it does, as the surfaces then read their maps as many levels finer (the
  camera block's texture bias). A texture asks for as many texels across as the most of its materials do (`need scale`
  texels a pixel): a material repeated `uvScale` times a unit asks for that many times less, a layer laid by the
  world's position (`triplanar`) for its metres' worth. Copies past their reach, not drawn, ask for nothing.
  Apart from that the same is measured of the copies the camera's view drew on its last frame, through its frustum
  and occlusion (`lastVisible`; glass counts as seen): what is seen. Seen as the cull sees it, by each copy's box: one
  whose box shows past what covers it counts, so from a car's seat its motor under the bonnet is seen too.
- **Copies a pass draws itself.** A pass that draws copies of materials in runs of its own, not through the scene's
  culls (small things laid by the thousand), holds them measured (`GpuMaterialTable::acquire(material, true)`) and tells of
  them every few frames through a `TextureStreaming::Copies`: for each material and mesh, the nearest of its copies and
  the nearest it drew on its last frame (`Copy`: metres from the eye to the copy's nearest point, its mesh's
  `uvMetres`, its scale). They are asked for by the same rule as the scene's, on the last measure's screen and lead
  (`pixelsPerUv`), and a texture asks for the most of the two. What a pass told holds until it tells again
  (`due()` says when) or its `Copies` goes.
- **The budget.** When what all the textures ask for is over it, what no seen copy asks for gives way first: each
  texture is asked for the same share of what its unseen users ask, the largest that fits, down to none (what its seen
  users ask, its tail where none is seen); only then the seen give way, by a share of theirs
  (`TextureStreamingPlan.h`, apart from the device so the engine's tests try it). Within a share a texture whose need
  is just over a level's texels gives that level up first, and the nearest, asking for more than they have, keep
  theirs longest: not a level off every one, so a view a little over the budget loses a few levels it hardly needed.
  From a car's seat what stands behind and beside it waits (the trailers by it, the bushes at its back), and the dash
  keeps its levels. The shares are raised again only as far as fits well inside: back from a peak (`stream` turned
  off and on, a bake holding its textures) they stop within 90% of the budget (`PlanSettings::lowerAt`). Levels are
  let go of first, those asked for longest ago first, and kept `keep seconds` while there is room; the finer ones are
  read those most levels short first, at most `changes at once` under way.
- **Held whole.** A material held by anything that neither measures nor tells its copies (`GpuMaterialTable::acquire`
  without `measured`) holds its textures whole, and so does a `TextureStreaming::Held` (a bake, which waits for
  `ready()`). `stream` off holds every one whole, and a model's textures are then read whole as they load.
- **Looking at it.** The bridge command `textures` and the debug window Engine/Textures: every texture read from a
  file, the levels the device holds of it and the first one asked for, what it takes, the models holding it, sums by
  kind and folder; each streamed one's need, all its users' and its seen ones' (`need`, `seen`, texels across); the
  budget, what the streamed textures hold and ask for, the shares of the needs held (`fitSeen`, `fitUnseen`), and the
  changes under way and still to make (`pending`: levels still to read, and levels kept unasked waiting their
  `keep seconds`). And every texture on the device, the passes' own and their targets as well, by the name it was made
  with (`TextureDesc::debugName`; `RenderHardwareInterface::textureGroups`, counted on every backend as it is made and
  let go of): `byName` in the command, "Every texture on the device by name" in the window. Those read from files are
  one name a kind ("Texture files", "Texture file arrays", "Far copies of texture files"); one made with no name is
  counted by its size and format.
- **What it does not hold.** Only textures read through the cache stream. A texture made otherwise stays as made: a
  picture loaded `Raw` or `Compressed`, an array, a pass's own targets and maps.

## Meshes streamed

A model's mesh with levels of detail holds on the device only the levels the screen asks of it, inside a budget
(`assetsModule/modelModule/MeshStreaming.h`; the numbers are `SFE::Params` group `Geometry`, `stream...`, the budget
`streamBudgetMiB`). The mesh the CPU keeps is what is sent up -- the game's systems read its vertices too --; nothing is
read from disk again.

- **How a chain lies.** A chain (a mesh with its levels, `Mesh::lodIndices`) is laid by its levels: the vertices its
  coarsest level uses first, then those each finer level adds, so any level is the start of the vertices with its own
  indices over them (`MeshStreaming::levelOrder`, `MeshStreamingPlan.h`). Held from level `h` on, a chain is one piece of
  each buffer: the vertices up to `h`'s, and the indices of every level from the coarsest down to `h`, the coarsest first.
  Finer, the piece grows at its end; coarser, it gives up its end where it is. Each level's entry in the mesh table points
  at its own indices in the piece; every entry of the chain tells the finest level held (`GpuMesh::lodHeld`), and
  `lodCount` where it holds none, not even its coarsest -- its entries then point nowhere.
- **The pool.** Each of the shared buffers is one set of free ranges (`MeshStreaming::FreeRanges`): the meshes held
  whole are put up nearest the start and never moved (a `RenderMeshData` is copied and kept), a chain's piece where it
  fits best. A piece made finer grows in place where the units after it are free, and is otherwise moved whole to where
  there is room -- what it held copied on the device, its old place let go of. Where no free range is long enough though
  all of them together are, a stretch is made free by moving the few pieces in it elsewhere (`MeshStreaming::clearing`),
  one at the frame's end for all the levels of the frame short of room, which wait for it together; where not, and as
  soon as a plan holds more than they do, the buffers are made larger, a quarter at least, everything where it is: new
  buffers, filled from the old ones on the device, what is free, let go of or not written yet left out. They are made as
  large as the plan holds and an eighth more. Together they stay inside the budget: the plan holds eight ninths of it, and
  a buffer is made larger only as far as the budget leaves of the other -- at that bound a level short of room waits for
  what is let go of and what is on its way, and once none is and it still does not fit, the buffer is laid again as long
  as it is: what is held whole where it is, every piece laid around it, the largest first, each in the first free range it
  fits (`MeshStreaming::layAgain`), so what is free gathers at the end. Laid again so too, smaller, once half as large
  again as the plan holds, or past the budget where that fits inside it. What is put up is never kept waiting: made
  larger past the bound if it must, and laid again inside it after.
- **Off the device's thread** (`MeshPool`, the registry's buffers; `MeshLevelWork`, the levels made ready). A buffer made
  larger for the streaming, and every laying again, is made by a worker (`Tasks`, high priority): the new buffers, the
  layout, and the mesh table with every piece's entries where it lies then -- on the device too, made with its contents --,
  all put in place by the device's thread at the start of a later frame in a fraction of a millisecond (swapped, the
  growths on their way told where they lie, what one wrote by then copied with the rest). While a laying is worked out no
  level is made or begun and nothing is put up (a model put up waits for it: `MeshPool::finish`); what is let go of is
  still given back. The bytes are moved at the start of the list of the frame whose table points at them
  (`MeshVaoRegistry::recordMoves`), each buffer's ranges one command (`cmdCopyBufferRegions`): a frame draws from the
  buffers and by the entries its table went up with (`MeshVaoRegistry::sendTable`, `drawnEntry` -- the table as it was
  kept while the frame is drawn, where the pool was laid again in it), and what is moved after -- a model put up while the
  device's thread waits in the frame -- is the next frame's. Room taken and not written yet is never copied over.
- **Made ready by the workers.** A finer level asked for is given its room on the device's thread, and a worker lays its
  vertices and indices and writes them where they go (`Tasks`, normal priority); the frame after it is done, the table
  points at it. At most `streamFrameMiB` is on its way at once (one chain at least), the frame's levels given to the
  workers a few to a job; at most `streamFrameChanges` chains are changed or tried a frame on the device's thread, the rest
  waiting for the next frames in the plan's order -- where a view is left or another comes thousands are asked at once,
  each a little of the device's thread. What is let go of is given back once no frame in flight reads it.
- **What is drawn.** The culls draw a copy at the level its size asks for and no finer than its chain holds
  (`gpu_cull.cs`, `scene_copies.cs`): till the finer one is there, the finest held, whole. A copy in the scene's tree whose
  chain holds none is drawn by its impostor or its voxels whatever their size; a list's copy (one with a reach) none
  holds is not drawn. Glass, drawn at its full level, draws the finest held, and nothing where it holds none.
- **What is asked.** With the textures' measure (`GpuScene::measureNeed`, `shaders/gpu_need.cs`, the tree's copies in
  `scene_need.cs`), every `streamMeasureEvery` frames: for each chain the most pixels across any of its copies covers,
  from its box's centre less the textures' lead, on the screen the levels are picked by (`sfe_lod.glsl`); the level
  asked is the one the culls draw a copy of that size at (`LodRule::sfeLodLevel`, the camera's `lodPixels` and
  `lodLostPixels`). It is the same in every direction, so turning asks for nothing new. The ground within the square it
  is drawn dense over asks for its full level, as it is drawn there; a caster asks by the shadow views' coarser pixels;
  glass for its full level. A copy in the tree that shows as its voxels wherever the camera stands within the lead,
  whichever way it looks, asks for no level, nor does a list's copy past its reach and the lead. Apart from that the same
  of the copies the camera's view drew on its last frame: what is seen (a caster alone never is).
- **The budget.** The meshes held whole count first; the chains have what they leave, their coarsest levels among it.
  Over it, the unseen give way first: every chain asks as if its copies were a share of their size (`Fit::unseen`, the
  largest that fits), then the seen do the same (`Fit::seen`), as the textures share theirs. The shares go back up only
  as far as fits inside 90% of it, levels no longer asked for are kept `streamKeepSeconds` while there is room, and let
  go of first, those asked for longest ago first; then the coarsest levels of the chains none asks for, which come back,
  those asked for last first, once all that is asked for is held and they fit inside 90%. The finer ones are sent a
  chain holding none first, then the seen, then those most levels short. Where even the coarsest levels asked for are
  past the budget, they are held all the same, every other level let go of, a warning says so each time it comes past
  and the bridge's report (`lastPlan.over`); and the scene lets its far forms show more of its error, measure by
  measure, till they fit (`MeshStreaming::pressure`, at most `streamPressureMost`): the threshold of its perspective
  views' walks and of what is asked is that much larger, so more copies are drawn by their impostors and voxels and ask
  for no level. Once what is asked fits well inside again, it goes back more slowly. What the lists' copies (those with a
  reach) ask is the application's to make smaller.
- **Held whole.** A pass that draws a chain by itself, not through the culls (an impostor's bake), holds the level it
  draws with a `MeshStreaming::Held` and waits for `ready()`. `stream` off holds every chain whole; a chain put up while
  it is off stays whole for good. Clustered chains (`Geometry/clusters`), meshes with no levels and the scatter's own
  buffers are not streamed.
- **Waiting for it.** What waits for the picture (`SFE::Pending`, the shots) counts the chains still to be made finer,
  those on their way among them (`meshes`).
- **Looking at it.** The bridge command `geometry`, under `streaming`: the buffers' bytes -- held whole, the coarsest
  levels, the finer, let go of and free --, what the plan holds, the free pieces, the chains holding none and the others
  by the finest level each holds; the changes still to make and those on their way; what was sent and moved, how often a
  buffer was made larger or smaller and a stretch made free; and the last plan's fit, what it asked and held, the
  coarsest levels it holds and the chains it holds none of, against the budget left for the chains.

## Copies drawn at any distance

An application gives the scene models and copies of them; how far each is drawn, and as what, the engine decides, view
by view -- the camera's, each cascade of the sun's shadow, the sky's cover and each face of a point light.

- **What the application gives.** A shape of a model's parts (`GpuScene::addShape`, its model's voxels with it,
  `Model::voxels`) and its copies (`GpuScene::place(shape, transform, reach)`), moved, reshaped or taken out between
  frames (`movePlaced`, `reshapePlaced`, `unplace`). A copy with a reach is drawn by its triangles within it of the
  player's camera and not past it; one with none (0), and no glass, goes into the scene's tree and is drawn however
  far it shows. An application draws nothing of its own past a copy's reach: no impostors, no far pass.
- **Copies that move, and copies with a pose.** Many moved at once (a heap's pieces tumbling) are taken together by the
  next scene update, their transforms sent up in runs of ids. A copy of the tree that moves is the lists' while it does,
  culled one by one, and back in the tree once it has lain still for `Geometry/stillSeconds` (1): the tree's cells are
  not made again under it every frame. A copy posed by bones of its own (`GpuScene::posePlaced(id, bones)`, its shape's
  skin's in its model's space, as an `ArmatureBonesComponent`'s) has its parts hung from bones drawn by them, from room
  of its own in the bones' buffer (`RenderSystem::boneRange`), by the lists; without a pose those parts are left out and
  the rest is the tree's.
- **The application's look on it, near and far.** Its surface hook (`sfe_user_surface.glsl`) is called on every surface
  the G-buffer has: the default one, a cut-out's (`g_buffer_masked.fs`, leaves and cards, after its cut) and the voxels'
  -- a voxel a surface with no maps (`SFE_SURFACE_UNMAPPED`; the hook's file says what each is given) -- its frame data
  (`UserFrameSet`) bound for each. Words it writes for a copy's id (`EntityUser::set`, as for an entity)
  are the copy's own at every distance: its triangles drawn by its parts' bins for groups that read words (made the
  first time a copy of the shape has any), its voxels -- a copy's own and those it put in a cell -- reading them by the
  copy they are of (`voxel.fs`, `SceneCopies::setWorded`); they go with the copy (`unplace`).
- **The tree.** The copies drawn at any distance in a tree of cells (`SceneTree`, `Geometry/tree`, on): each view
  walks it on the GPU (`SceneCopies::cull`: `scene_clear.cs`, `scene_nodes.cs`, `scene_copies.cs`, `scene_args.cs`,
  `scene_bins.cs`, `scene_scatter.cs`, `scene_bricks.cs`, the dispatches after the first sized by what the one before
  counted, `cmdDispatchIndirect`), taking or passing over a cell as a whole -- its frustum, a cascade's texels, and in
  the camera's second phase the depth pyramid of what its first drew. The rules are the CPU's own, one text for GLSL and
  C++ (`sfe_scene_cull.glsl`, `sfe_voxel.glsl`, `sfe_lod.glsl`), and `Geometry/treeCheck` reads one walk of every view
  back and logs where it differs from the CPU's (`SceneAggregates::walk`).
  The tree is on only where the walk's pipelines are made on the device (`SceneCopies::made`,
  `RenderHardwareInterface::pipelineMade`: OpenGL makes a pipeline asked for off its context's thread later, and its
  driver links none that reads more storage buffers in a stage than it has, NVIDIA's 16 against the walk's 16 to 31):
  while they are being made, and on a device that makes none of them, every copy is culled one by one, as with
  `Geometry/tree` off, which the log says once with the shader not made. The same holds for drawing by clusters
  (`SceneClusters::made`).
- **The far representation.** Each model's voxels, made as it loads and kept in the model cache (`VoxelModel`,
  `Geometry/voxels`, on): levels each half as fine as the last, a voxel the colour, normal and cover of what is in it,
  a sheet's piece of plane where its triangles lie in one. And each cell's aggregate of everything under it, made from
  its copies' voxels on the workers as the views' walks ask for it, nearest first (`SceneAggregates`, `Geometry/
  cellsBuilding`), within a budget of 512 MB, those drawn longest ago let go of. A walk stops at the first cell whose
  aggregate shows within the screen's error (`Geometry/voxelPixels` on a screen 1080 lines high, `voxelTexels` in a
  shadow map) and whose largest copy shows no larger than `Geometry/copyPixels` (6): a cell stands in for copies too
  small to draw one by one, never for a forest's trees, whose own far forms cost less. It draws it in place of
  everything under it; under the rest each copy is drawn as its shape's impostor where that shows within the error, else
  as its model's voxels where a level of them does, else by its triangles at its level of detail. A model whose copies
  are stretched past its finest level is made finer for the cells (`VoxelModel::finer`, `Geometry/voxelsFinest`).
  A level strays by its edge: a copy is drawn at the coarsest level whose edge shows within the view's error
  (`sfeVoxelLevel`), a cell's aggregate errs by its voxels or by its copies' levels it takes, whichever is more.
- **One measure for every far form** (`PictureMeasure`). A far form and its triangles drawn from the same way, each
  texel what it covers and its colour (linear, times the cover); the difference looked at square by square at every
  scale, a texel, two, four... to 128; a square whose mean differs by no more than `Geometry/measureShare` (0.25) of a
  pixel shows as the same. So the form strays by the coarsest scale at which some square still differs by more, times
  what it differs by there: an edge moved by d strays by d, a stroke lost w wide by w, a speck of noise by a texel. The
  view's threshold judges that as it judges the triangles' own error. The engine measures each impostor so as it is made
  (below): what one strays by follows from no rule, a sheet's or a crate's three times a crown's. A voxel level is not
  measured: it errs by its edge, which the tests hold to the same measure (`tests/engine/FarFormMeasure`: the triangles
  sent rays at as the voxels are made from them, `TriangleRays`, the voxels as `voxel.fs` draws them), on 66 models of
  litter and young trees no more than 1.12 of it. The tests measure an impostor there too, drawn by `impostor.fs`'s own
  code but apart from the GPU's raster, to hold the engine's measure to (`FarFormReport.Models`, `SFE_FAR_FORM_MODELS`
  the models, against the command `impostors`).
- **Impostors.** Every shape (of more than `Geometry/impostorTriangles` triangles at its coarsest level, 0: a few
  hundred triangles of a crown's cut-out cards far off cost more than its impostor) has pictures of itself from 256
  ways (`SceneImpostors`, `sfe_impostor.glsl`; `Geometry/impostors`, on): a 16x16 octahedral grid of frames, its upper
  half only (`hemi`, the frames closer together) while every copy of it stands upright, each texel its colour, normal,
  depth, roughness, metal, occlusion and part. They are made on the GPU when a view wants them (`ImpostorBakePass`,
  before any view: the shape's parts drawn into 256 layers at once by its default surface -- maps, cut-outs, the
  material's decals, the application's dissolve hook --, and into 225 more from the ways it is measured from, then packed
  into its place in the atlas), `Geometry/impostorBakes` (2) a frame. The atlas is `impostorLayers` (128, 512 MB) layers of 512x512, 16 cells each; a shape's place is a whole
  layer (32 texels a frame, 4 levels), a quarter (16) or a sixteenth (8). Frames and texels share the layer as the
  tests' measure finds they stray alike: 8x8 frames of 64 texels strayed 0.17-0.29 of a box's radius between the frames
  for a texel of 0.03, 16x16 of 32 stray 0.10-0.16 for a texel of 0.06. The walks tell, for each shape, how many
  copies wanted it whose coarsest place that would do is each size, and the cells are shared out by the drawing they
  save, a copy served saving the triangles of its shape's coarsest level (`ImpostorShare`): the step that makes some
  shape's place finer for the most drawing saved a cell is taken, then the next, while cells are left
  (`SceneImpostors::plan`, every 30 frames) -- a large tree many copies want near and far gets a whole layer, a small
  piece a few want far off a sixteenth. The cells left then make the places given finer, the most pixels of the picture
  made as sharp as it a cell first, as many sizes as that takes: the walks tell too, for each copy, the coarsest size
  whose texel shows no wider than a pixel of the picture (the resolve's output's, where it draws the render up), as a
  surface's texture is read. A texel showing up to the error wide spreads what is thinner than it (a fence's pickets a
  grey band, a dead tree's trunk a dotted faint line): the error decides where a copy is its impostor and what that
  saves, the picture's pixel how sharp it is where the atlas has room (the atlas as shared out, and the cells every copy
  as sharp would take: the bridge command `impostors`, the panel Engine > Impostors; the command also counts the shapes
  by what they were measured to stray by). One wanted finer is made again in a larger place, keeping the old till then;
  places of shapes not wanted lately, then of those made finer than their share, go to the next. What one strays by is a
  texel of its frames or what it was measured to stray by, whichever is more: as it is made, the triangles are drawn
  from the middle of each cell of the frames' grid too -- the ways furthest from the frames an impostor is drawn from --,
  the impostor drawn from there as `impostor.fs` draws it (`impostor_measure.cs`, the same `sfe_impostor_hit.glsl`), and
  how far the two pictures part found by the one measure (`PictureMeasure`, above); it is drawn from once that comes
  back, a few frames on. A copy is drawn as its impostor where that shows within the view's error, as voxels are, else
  by its voxels or its triangles. A shape is made again when its meshes, parts or materials change
  (`MaterialRules::materialHash`).
- **How they are drawn.** The triangles: each part of a copy in a bin, a batch of the draw group its material belongs
  to whose command the walk writes, so the group draws it with the rest of the scene's instances. The voxels
  (`voxel.vs`, `voxel.fs`, `GpuScene::drawVoxels`): each brick of 4x4x4 the three faces towards the eye, the eye's ray
  walked through its voxels, each crossed stopping it as often as it is opaque, by noise of its own -- the light through a
  crown what its voxels let through. They sway in the wind as their copy's parts do, and write the G-buffer, the sun's
  maps (their leaves' holes as the triangles'), the sky's cover and the point lights' maps. The impostors (`impostor.vs`,
  `impostor.fs`, `GpuScene::drawImpostors`): a card before the copy's box facing the eye, cut to the box's corners on
  it, its texels taken from the three frames the eye's way falls between, each stepped once along its depths, blended by
  their weights and covered by noise; its depth no nearer than the card. In the same passes as the voxels, swaying as
  they do, the application's surface hook called on them as on a voxel. In the G-buffer the voxels and the impostors of
  copies with no words of their own are drawn by their shaders' `SFE_NO_WORDS` variants, as the triangles' bins are
  (the application's code for the kinds that write words left out: on far trees it held half the impostors' time), those
  with by the variants that read them -- a cell's voxels so where a copy its voxels are of has words.
- **By clusters.** A model loaded with its clusters (`Geometry/clusters`: `ClusterMesh`, its meshes cut into clusters of
  up to 128 triangles, groups of them simplified to half and cut again, up to one root) has them in the mesh registry's
  pool (`MeshVaoRegistry::clusterBuffers`: the clusters, the walk's nodes, each cluster's vertex list and its triangles).
  A mesh of loose pieces -- needle sprays, leaves, twigs, which the simplifier cannot collapse -- gets as coarse as its
  levels of detail do: a group drops its narrowest pieces whole (those wholly in it, never the mesh's widest few; MeshLod.h's
  `pieceWidth`), the places where another section of its model meets it with it, its error growing by the widest dropped;
  a group of such pieces alone may leave nothing. What it has lost -- the widest stroke gone, a twig, not a
  card -- is held to the levels' budget of its own (`lod lost pixels`) as its error is to theirs.
  A skinned mesh is cut and simplified in its rest pose, each cluster, group and node naming the bones its vertices hang
  from (`ClusterBones`; a group all its members' and those under them'), and a copy is walked in its pose: each sphere
  placed by the copy's bones it names -- its detail at the nearest of them, stretched by the most stretched, so a group
  never shows less than one under it; for culling round all of them and as far again as they spread, which holds a vertex
  blended between them --, a cluster one bone carries culled by its cone turned with that bone, none on several
  (`ClusterSelect`'s `pose`, `sfeClusterPosedPixels`, `sfeClusterPosedSphere`). A part of a vehicle hangs from one bone,
  so its clusters are placed exactly. Its records hold the copy's bones for the vertex shader's skin.
  A draw group of such meshes -- no relief or fur, the ground's levels apart, the engine's vertex
  shader -- is drawn by them while `Geometry/clusterDraw` is on (`GpuScene::DrawGroup::clustered`): each copy's level of
  detail chosen cluster by cluster, the side of a large mesh near the camera finer than its far side, a cluster out of
  the view, facing away (its normals' cone, a one-sided group's in the camera's view) or hidden by the depth pyramid left
  out. A shadow of the sun's cascades or of a point light draws a closed caster by its side away from the light alone
  (`GpuScene::ShadowSide`): its clusters wholly facing the light are left out, the cascades' opaque pipelines leaving out
  those faces anyway, a point light's map taking the far side's depth. The cluster pass (`SceneClusters`, `sfe_clusters.glsl`) runs for every view after its cull and its tree's walk:
  the group's batches' copies -- the cull's and the walk's, a copy of the tree drawn by its triangles at its mesh's first
  level -- taken as jobs and their commands emptied (`cluster_gather.cs`); each job's mesh walked down its nodes a tier at
  a time, the clusters picked by the rule the CPU's walk has (`sfe_cluster_lod.glsl`, `ClusterSelect`; in the camera's
  first phase those the last frame's depth hides kept for the second) and each given a record among the view's visible
  instances (`cluster_walk.cs`); each group's one command written over a run of the view's indices (`cluster_draws.cs`),
  whose indices are written then (`cluster_expand.cs`), each the record's slot over the corner of the cluster's vertex
  list. Its vertex shaders' `SFE_CLUSTERED` variant pulls the vertex from the streams by them (`sfe_vertex_input.glsl`,
  `GpuScene::VertexKind::Clustered`, a skinned group's `ClusteredSkinned` its bones and weights too; its pipelines have no
  vertex input) and is otherwise the same shader: the material, the words, the wind, the skin. The draws stay indirect -- no mesh shaders, which Direct3D 11 has none of -- and as many as
  before: a group's one command. The lists grow to what the views asked for a few frames back.
- **Specks.** A copy the cull takes one by one -- a moving one, a skinned one, any not in the tree -- fewer than
  `Geometry/leastPixels` (2) pixels of the picture across, from its nearest point, is not drawn in the camera's views
  (`gpu_cull.cs`): it would cost its whole mesh's vertices for a speck. Its shadow is the cascades' (their `minTexels`).
- **The error budget.** `Geometry/budgetMs` (0, off: the errors as set, the mode every comparison is made in) is the
  GPU's milliseconds the passes drawing the scene's views (Geometry, CascadedShadow, SkyCover, PointLight) may take.
  Over it every error the views pick their levels and voxels by grows, under it shrinks back to its own
  (`GeometryBudget`): smoothed, at most `budgetRate` octaves a second and slower near the budget, holding within
  `budgetDeadZone` of it, never past `budgetMost` times its own. Each octave grown is judged once the time has settled
  after it: one that took less than 3% off is given back and held (a frame held back by what no error moves costs no
  look). Its state is in the profile command's report (`errorBudget`) and `RenderDebugInfo`.
- **Looking at it.** `Geometry/showVoxels` draws the voxels in flat colours, lit: a copy's own blue, a cell's orange,
  every other level darker. `Geometry/treeCheck` compares one walk of every view with the CPU's; the bridge's `drawn`
  counts what each view drew.
- **Measured** on the game's map at 2560x1600 (RTX 5080), the tree against every such copy culled one by one
  (`Geometry/tree` off): the frame's GPU time 6.3 against 7.0 ms in the forest and the bog, 11.1 against 11.3 on the
  meadow, and the frame rate 146 against 102, 78 against 69; from 300-700 m above the forest 89 against 77 fps and 55
  against 46. The voxels against the same copies by their triangles (`Geometry/voxelsDrawn` off) cost the same on the
  GPU within 0.5 ms either way: at the default error a copy turns to voxels only where its triangles are as small.
  Their cost is the ray's walk through a brick's voxels (from 700 m above the forest 7.5 of the G-buffer's 10.9 ms, the
  bricks' faces alone 1.3), and it falls with the error: at 4 pixels the frame there takes 10.1 ms of GPU against 15.2.
- **What it does not do yet.** A copy with glass, a pose of its own or still moving is never in the tree. A voxel takes no decals,
  and its hook has no texture coordinates or maps of the material. The voxels' cost is their fragments: a brick's faces
  are walked voxel by voxel, and with the error raised past a few pixels their coverage shows as a still grain.

## Things scattered over the ground

Grass, flowers, a forest floor's plants, reeds, lily pads: too many to be copies of the scene, each a small model grown by
rules over a heightfield and drawn by the engine (`Render::Scatter`, `ScatterPass`, the pass "Scatter" right after
Geometry). The application gives the models and the rules; the engine decides how far each is drawn, how fewer of them
stand for the rest further off, their levels, their shadows and the far ones on the line of the ground against the sky.

- **What the application gives.** Layers, before the renderer is made (`Scatter::add`): each a grid of cells
  `spacing` metres apart and the kinds of thing its cells grow, `perCell` at most, each kind its model files and how it
  is seen (`Scatter::Kind`: its size, how far it stands for that size, how much fewer of it may be grown to make up
  for the rest, how far the wind leans it, a word handed to the hooks). A model's mesh with a double-sided material is
  cards -- blades, leaves, petals -- lit from the side seen and letting the light through, drawn by its biggest cards
  further off (`ScatterRules::cardLevel`, `Scatter/cardsPixels`, `fewestPixels`); a single-sided one a solid surface
  with its material's relief (a moss cushion, a lily pad), tessellated near. The field is a heightfield entity with a
  `ScatterComponent` (which layers grow on it): the first in the world when the pass is made, each scene loaded after
  with one in its place. A layer's density tuned (`Scatter::setSpacing`) or the rules changed (`Scatter::placeAgain`)
  places everything again and bakes the map again: an application that hands its hooks data as it takes a scene asks
  for it then, whichever of the two heard of the scene first.
- **Its hooks.** Shaders of the content's of the same names stand in for the engine's (`sfe_user_scatter_*.glsl`,
  their files say what each is given), each with the application's frame data (`UserFrameSet`): the map of the whole
  field (`sfeUserScatterMap`, four numbers a point, baked once and read back: a layer's chunk none of its `grows`
  channels reach is never placed), a cell's things (`sfeUserScatterGrow`: where each is rooted, its scale, turn,
  shade, model and word, by `sfeScatterPut`), whether a thing shows now (`sfeUserScatterShown`), its pose this frame
  (`sfeUserScatterPose`: two vec4s of the application's own after the engine's) and a vertex as the pose moves it
  (`sfeUserScatterVertex`). The engine's own grow nothing.
- **Placed by chunks.** A layer's chunks of 16 metres in reach are placed on the GPU (`scatter_place.cs`), nearest
  first, `Scatter/placePerFrame` a frame, into a slot of one pool as big as the chunk's band keeps: the first band
  out to twice where the layer's things start to thin, each further one twice as far, keeping a quarter as many
  (`ScatterRules::band`, `worthPlacing`, `bandRoom`). A chunk is placed again when it comes nearer than its band or
  two bands further off; a prop with a collider (`ModelComponent::collider`) keeps its footprint clear.
- **Drawn.** Each frame the things of the chunks in view are sorted on the GPU into lists by shape and level, the
  eye's and each cascade's (`scatter_cull.cs`), posed (`scatter_pose.cs`) and drawn by indirect draws into the
  G-buffer and the sun's cascades. A thing is drawn while it stands `Scatter/reachPixels` tall on a screen 1080 lines
  high, shrinking away over the last of its reach (`fadeFrom`); under `fullPixels` fewer of its kind stand for the rest,
  each grown for them (`ScatterRules::thinned`): the same share of the ground covered, the triangles falling with the
  square of the distance. Into a cascade a thing goes where it spans `shadowTexels` of its texels and its shadow falls
  within `shadowSeen` metres of the eye's view.
- **The far ones.** One layer (`Layer::skyline`) goes on past its reach where the ground meets the sky: the line found
  on the workers from the field's heights and what the application says stands over them (`Scatter::skyline`'s
  `StandsOver`, a forest's crowns), the cells near it on lattices twice as coarse each doubling of the distance
  (`ScatterRules::representative`, `rank`, `lasts`), what grows in each the application's (`SkylineGrows`, from the
  map read back), out to `Scatter/farReach`. Both callbacks are called on the workers, taken anew as each march starts:
  what they read is the application's own copy, which it sets anew with them as it takes a scene.
- **Looking at it.** The bridge's `scatter` counts what the last frame drew by zone (every card, the biggest, the
  fewest, thinned, shrinking away, far), the chunks, the pool and the shadows, and each layer's distances;
  `{"zones": true}` (`Scatter/zones`) draws each thing in its zone's colour. The panel World/Scatter shows the same.

## Code patched while it runs

`hotPatchModule/` puts rebuilt code into the running program, at the start of a frame, with no restart: an edit to a
`.cpp` of the application or of the engine is tried in the world as it is. It reworks blink's linker
(github.com/crosire/blink, `hotPatchModule/LICENSE-blink.md`) to work inside the program itself.

- **What it needs.** MSVC x64 on Windows; the program linked with `/MAP` beside its executable (`<exe>.map`) and its PDB,
  incremental or not; and `EngineConfig::hotPatchBuild`, the command that rebuilds the application's libraries -- not
  its executable, which is in use (the game: `cmake --build ... --target LitterallyGame`, `src/runtime/main.cpp`).
- **How it is asked.** The bridge command `hotPatch`: `{"build": true}` builds and patches, `{"scan": true}` patches in
  what something else rebuilt, `{"watch": true}` patches whenever object files are rewritten, `{}` says where it is and
  what the last request came to (`{"find": "part of a name"}`: the functions given new code with that in their names).
  In the program itself: Ctrl+Alt+F11, or the debug window "Hot patch".
- **What it does.** The object files newer than the program (by the PDB's list of them) are read and linked into memory
  within 2 GB of the program: each of their functions compared with the program's of its name (the bytes, and where
  each relocation leads), those the same left as they are, the rest given their new code -- the old one made to jump to
  it, and the older patches' too. A static the program has (writable data, a function's local static and its guard) is
  the program's, so its value goes on; a new one is the patch's own, its initialiser run once; a constant (read-only
  data) is the patch's own copy, so a changed one is seen. A guard of a function's statics goes with the static it
  guards, found in the code the program makes that static with, not by its name: the compiler numbers them by its own
  count, so a static added before another renumbers that one's guard, and by name the new static came out made already
  and the old one made again over itself. That code is the static's own function where the program has it on its own,
  else the program's of each function the patch makes it in: one object file inlines a template function where another
  calls it (a system's type number, `ecss::SystemTypeCounter::type<T>`, made inside `getSystem<T>` in one and by a call
  in the program's). Not found there, an inline or template function's guard, one name in every object file, is the
  program's of that name; a static of one file's own function, or one the program makes with no guard (a constant),
  is refused aloud, since a guard of the patch's own would make it again over what the program holds (a type number
  given anew: every `getSystem<T>`, the program's too, found nothing). Exceptions are thrown and caught across old and
  new code. The jumps are written with every other thread held and none at the start of a function to change (else it
  tries again the next frame).
- **When it crashes.** A patch is logged before it goes in, with the functions it gives new code to, so a crash report's
  last lines say what came with it; the report's stack names a patch's functions (`hot patch!<function>+0x..`) and walks
  on through them by their unwind data (`LogsModule::CrashReport::nameCode`).
- **What it cannot do (a restart).** A type whose layout changed (members added, taken out or moved, a virtual function
  added): the objects already made keep the old one. A new `thread_local`. A new source file (the PDB does not have it).
  A function of under 5 bytes with no padding before it stays as it was, said in a warning.
- **Measured on the game**: opening the program the first time about 1 s (its 200 MB map read); linking 25-110 ms;
  putting it in 100-150 ms, the frame held for that. The build itself is the most of it: 10-25 s for one of the game's
  bigger files.

`engine_tests` patches itself (`tests/engine/HotPatchTests.cpp`): `tests/engine/hotPatch/Subject.cpp` built in as
version 1 and on its own as 2, 3 and 4, put in while another thread calls it.

## The backend changed while it runs

Every graphics part of the engine can end its life on the device and begin it again without the world ending: the
device is made anew, on the same backend or another, between two frames. For debugging one backend against another in
the same run: `Engine::askBackend`, the bridge command `backend {"name": "d3d12"}` or the debug UI's Engine > Backend
(the same backend makes the device anew).

What holds anything on the device joins its life (`renderModule/DeviceLife.h`) with two calls: `end` lets go of every
device object it holds and keeps what the CPU has, `begin` makes them again on the device there is now from what it kept.
The assets join first and begin first (`Layer::Assets`: the textures, read again from their files or made again by whoever
made them in memory, `TextureHandler::madeBy`; the meshes, written again where they lay, a streamed one with the levels it
held; the fonts, the sky's tables), then the systems (`Layer::Systems`: the renderer with its passes, frame sets and the
scene's lists, then a game's systems). Ids are not kept: a new device gives new handles, so nothing keeps one across a
change -- a material names its texture (`MaterialData::texture`, read on the device by `device()`), a pass takes what it
binds as it is made, a cache keyed by a handle is let go of with the device. A part that holds through a `Membership`
leaves as it goes.

At the start of the next frame (`Engine::changeBackend`) the device's thread is stopped, every part ends, last joined
first, and the front every cached `RenderHardwareInterface*` points at (`rhi/RhiSwitch.h`) makes the new device. The
front books every object made and let go of through it, by kind and name: it refuses to change while anything is left
on the old device, and names what is (`RhiSwitch::live`). Between the old device and the new, the window is made again
for the next backend (`Window::remake`: a GL context for OpenGL, none for the rest); a backend that cannot make a
device puts it back on the one it was on. Then every part begins and the device's thread starts again. Calls from
other threads wait at the front's gate meanwhile. `engine_tests`' `DeviceLife` test makes the device anew twice on the
None backend and checks the passes, the world and what the device holds are as they were.

## When the graphics device is lost

A driver reset takes the device away: the Vulkan backend then says so (`rhi/GraphicsLost.h`), and from there on nothing drawn reaches the screen while the rest of the engine runs on. The engine decides nothing about it: whoever runs it asks `Render::isGraphicsLost()` after `update` and does what suits it. The game saves and starts itself anew (`src/runtime/main.cpp`); the bridge command `graphicsLost` tries that.
