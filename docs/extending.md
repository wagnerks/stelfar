# Extending the engine

What an application adds to the engine goes through the channels below, none of them named after a game's feature. Each
is described in its header.

- **One world rule** (`propertiesModule/SceneEvents.h`): a system or pass takes what is there when it is made, and is
  told of every scene loaded after (`SceneLoaded`). The engine's own go by it, and an application's should too. A
  system says it in one call, `takeWorld(this, "MySystem", take)`.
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
  (`sfeUserSurface`, early, `sfeUserSurfaceLate`, and `sfeUserSkin`: how much a texel of skin scatters); dissolve (`sfeUserDissolveKeeps`, `sfeUserDissolved`: what of a
  dissolving piece stays and in what colour, in the surface and in the shadow passes); glass (`sfeUserGlass`);
  lighting (`sfeUserLitSurface`: what a surface is lit with, its albedo and roughness, how much it mirrors, its sheen,
  the colour of the light that comes through it, how much of a lamp gets under its coat and shines in it;
  `sfeUserMirrorsSun`, `sfeUserMirrorsSky`, `sfeUserMirrorsLamp`: spots of the lights it mirrors besides, of the application's own
  shape, the light in a drawn eye;
  `sfeUserSunShadow`, `sfeUserAir`, `sfeUserOutlined`: how an outline is drawn); the finished picture's grade
  (`sfeUserGrade`, in the tonemap); water (`sfeUserWater`, `sfeUserWaterFilm`); media (`sfeUserMedium`, `sfeUserMediumLight`);
  ground (`sfeUserGroundOffset`); specks round the camera and their outlines (`sfeUserFieldSpeck`, `sfeUserOutline` in
  `sfe_user_speck.glsl`: a field's speck worked out from its number, the time and the field's words; `Particles::field`
  gives the fields, docs/primitives.md "Particles"). A G-buffer shader of the application's own that defines `SFE_GBUFFER_DEPTH`,
  `SFE_GBUFFER_STYLE` or `SFE_GBUFFER_GLOW` before it includes `sfe_gbuffer_surface.glsl` gives the surface a depth, a look
  or a light of its own. A lit screen, which must be seen on the finished picture as its picture was drawn, gives off
  `sfeLightShownAs` of it (`sfe_agx.glsl`, the tonemap's arithmetic and the way back through it) over the picture's gain,
  the eye's part of which is `FinalPass::kEye` of the frame before.
- **Whole numbers in a shader's data**: a whole number a buffer or a struct keeps (an index, flags, a model's number)
  goes in a `uint` or `int` lane of its own, never in a float's bits (`uintBitsToFloat(model | word << 16)`): a small
  one there is a denormal float, its exponent's bits nought, and Direct3D 11's compiler (FXC) takes it for nought and
  folds it away wherever it can tell the bits are small, IEEE strictness or not. The scatter's things lost their models
  so and were all drawn as the first (`SfeScatterPlaced::bits`). A float's own bits put in a word (`floatBitsToUint`, as
  for an atomic max) and read back are a float and stay. `Shaders.NoWholeNumberRidesInAFloat` holds the engine's shaders
  to it.
- **A material's shaders are made in the background** (`Render::MaterialPipelines`, the G-buffer's and the transparent pass's):
  while the world first shown is loading, a pipeline a material calls for is made at once; from then on it is made on a
  worker, and the frame does not wait (a shader never drawn before took over a second of a frame to compile). Till it is
  there the thing is drawn by the plain G-buffer shader where that is made, a cut-out or a see-through one not at all; those
  on their way are `shaders` in the bridge's `pending`. A pass of the application's own that makes pipelines by what its
  materials name keeps them in one of these.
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
- **Coarse shading**: a G-buffer shader that has a line `#define SFE_COARSE_SHADING` (before its first include) shades a block of pixels at once
  where the frame before was plain enough there, the depth and the tests still each pixel's: one drawn in rounds in its
  rounds, one of one round (`g_buffer_solid.fs`) as it is. Not a shader that cuts pixels out (a `discard` in a block
  takes the whole block) or writes its own depth. GeometryPass makes the rate image before the G-buffer
  (`updateShadingRate`, `shading_rate.cs`, a work group a block: a texel a block
  of 16 x 16, judged from the last frame's picture where each pixel was, by the velocity): a block goes two wide or two
  high where its pixels side by side differ by less than `Render/coarseError`, root of the mean square, so a few strong
  strokes on a plain face (a dial's print) keep it fine; and by no more than the block's own grain the other way hides
  (`Render/coarseHides` times it, from `Render/coarsePlainError` up), so lines on a plain face (ripples, planks) are
  shaded coarsely along themselves alone. Such a shader takes one pixel for whatever goes by how much a pixel spans, or
  its coarse blocks stand out of the picture as squares: its derivatives over `sfeFragmentPixels()`, and
  `sfePixelWidth()` in the place of `fwidth` (`sfe_fragment_pixels.glsl`; `sfeFilteredRoughness` and `sfeDecals` do).
  Read by the coarse fragment's, the detail that would bring the block back to fine is never drawn, and what fades out
  with distance is gone a step nearer the eye there. What a coarse block cannot show at all (lines two pixels apart come
  out one plain tone) is found by shading each block finely one frame in `Render/coarseLooked`, by turns, and judging it by
  that: it stays fine from then on. `Render/coarseShading` off, or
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
- **A cascade handed over to the next** (`cascadeShare`, `kHandoverFrom`, sfe_sun_shadow.glsl): from half the way between
  the eye and where a cascade ends its shadow gives way to the next one's, whose texels are some four times as wide. Over
  the outer fifth of the circle, as before, the change stood on grass as an arc. The way is told from the eye (it is in the
  block, `firstWhole.yzw`), not from the circle's middle, which lies ahead of it. A pixel looks up one of the two maps, by a
  4x4 pattern that is smoothed after, so the wider passage costs nothing: 0.69 ms at 1440p both ways, 2026-12-28.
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
- **Frame data** (`renderModule/UserFrameSet.h`): set 3, bindings 40-95, declared before the renderer is made, each with
  a stand-in (zero or white) until something is published to it, laid out and bound by every pipeline that compiles a
  hook or reads it (96-103 there are the engine's own, `declareOwn`), a compute one as well (`extend(ComputePipelineDesc&)`: a dispatch that works out from what the
  application publishes what its draws read).
- **Entity words** (`renderModule/EntityUser.h`): eight 32-bit words an entity keeps for the application's shaders
  (`sfe_words.glsl`: `vWords`, `vWordsMore`); word 7 is the writer's kind.
  An entity none reach (no words of its own, and the engine's G-buffer vertex shader, which hands on no others; a
  material's own vertex shader may make its own) is drawn in groups of its own (`DrawGroup::worded`) by its fragment
  shader's `SFE_NO_WORDS` variant (`GpuScene::fragmentVariant`), in which they are constant 0s, so the compiler leaves
  out whatever reads them: an application's code for the kinds it writes otherwise holds its registers for every
  surface, the game's solid surface 96 of them for 80 and 305 KB of code for 28 (the G-buffer 0.3 ms the cheaper in a
  forest). One with words is drawn by the variant for their kind (`SFE_WORDS_KIND=<kind>`: `sfeWordsKind()` is that kind
  or 0 there, so an application's code for the other kinds is left out as well -- ask the kind by it, and before anything
  the kind's code reads); by the shader as it is where they may be of any (a material's own vertex shader, a placed shape
  whose copies hold words of several kinds; the voxels and impostors of what has words, one list of them all). The scene
  reads an entity again when its words come, go or are of another kind (`EntityUser::takeKindChanges`); Params
  `Geometry` / `wordless` off draws every one by the variant that reads any kind's, to compare.
- **Near fade** (`sfe.glsl`, `sfeNearFaded`): a surface a few centimetres from the eye is dithered away so the camera
  never sees into it. Its discard turns off early-Z for every pixel the shader draws, so only what comes near the camera
  is drawn with it: GpuScene keeps where every copy it draws stands, entities and placed copies alike -- each one's box
  by the 16 m squares of the ground it covers (`mSpots`, `mSquares`; a box over many squares in a list of the wide
  ones), an entity's from its AABBComponent as AABB_UPDATED tells of a move (`markBounds`) -- and each frame takes those
  whose boxes lie within a few near planes of the camera (`nearFadeEntities`, kept a little longer as the camera goes),
  drawn in groups of their own (`DrawGroup::nearFade`); the rest by the fragment shader's `SFE_NO_NEAR_FADE` variant,
  and an entity with no box yet, which nothing can say is far, keeps it. A wood's solid surfaces drew a quarter faster.
- **Decals** (`renderModule/Decals.h`): pictures laid on a surface and worked into its colour, normal and roughness where
  the surface works those out (`sfe_decals.glsl`). A model's are in the file beside it, `<model>.decals.json`, in its rest
  position, so they ride on the parts they lie on; the world's, for a ground shader to read with `sfeDecals(kSfeWorldDecals, ...)`,
  in the file beside the scene or through the `decal` bridge command. They take bindings 96-98 of the user frame set, the engine's own.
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
  The producer names the copy the patch is drawn over (`TerrainPatch::host`, the heightfield model's entity); the engine
  knows that mesh by the copy alone, never by its material or draw class: where it reaches into the square it is drawn at
  its full level and its streaming asks for that level (`sfePatchHostWhole`, `MeshStreaming::kWholePixels`), its vertices
  strictly inside the square go under the patch (`sfeUnderPatch`), and the patch is drawn with its first G-buffer group's
  textures and fragment shader. Another mesh of the ground's material (a bank given as a mesh of its
  own) is drawn as it is, in the ground's turn and its rounds: a shader drawn in rounds has them whatever the draw class.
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
  (`sfe_gbuffer_surface.glsl`) that much, or as much as the application's `sfeUserSkin` makes of it texel by texel (the
  eyes, the teeth and the brows drawn on the same texture are not skin), in the normal's length that the lighting and the
  SSS pass read. Nothing else scatters so, whatever its colour: it used to be guessed from the albedo, which took earth,
  mud, bark and wood for skin, orange and waxy. A model gives it in its node's glTF extras (`skin`); an application sets
  it on the materials it knows are skin. A `SUBSURFACE` map still gives its own amount, texel by texel. The light that
  comes out from under it, of the sun, a directional light and a lamp alike (`sfeFromUnder`, `deferred_shading.fs`), goes round
  the edge the light leaves by Params `Skin/scatter wrap`, tinted by `SfeLitSurface::underTint` (`sfeUserLitSurface`).
- **Light through a body** (`MaterialComponent::translucency` with a `thickness`, of a solid surface): an ear, a finger, a
  candle glow lit from behind where they are thin. How thick it is at each texel is its thickness map, a share of
  `thickness`, green, in the `SUBSURFACE` slot: glTF's own `KHR_materials_volume` with `KHR_materials_diffuse_transmission`.
  Skin takes that light in by `Skin/through`, each colour dying with the thickness at its own rate
  (`SfeLitSurface::underFades`: blood leaves the red); any other such surface as a body of leaves does (`SfeLitSurface::through`).
  What else stands before the light shadows it: a lamp's map is asked `kSfeUnderThick` nearer the lamp than the surface.
  A lamp's map keeps a closed body's far side alone, so it cannot tell how thick the body is: the map of the model has to.
  From far, as a voxel or an impostor, nothing comes through such a body.
- **Heightfield** (`componentsModule/HeightfieldComponent.h`): heights of any producer, which the physics collides with;
  its mesh `AssetsModule::heightfieldModel` and its height `heightfieldHeight` (`assetsModule/modelModule/Terrain.h`).
  Its `shifts` move samples in the drawn mesh alone, x, y and z, and its `diagonals` say how each cell is split:
  texCoords and the height the shader gets are where a vertex is drawn, normals come from the moved neighbours; the
  ground patch takes both from `TerrainPatch::shifts` (RGBA32F, `tiledMap` of `heightfieldShiftTexels`, set 0 binding 36). Physics and
  `heightfieldHeight` keep the grid. `heightfieldCreases` (`assetsModule/modelModule/HeightfieldCreases.h`) makes them
  for any producer that hands it its height function: where the slope breaks along a line slantwise over the grid (a
  bank's top, a road's edge, a wall's), the nearest vertices go onto the line (under half a cell, the function's height
  there) and the cells along it are split along it, so the line is not drawn in steps a cell long; a crease's samples
  are kept or put back together, as it brings its cells nearer the function or not; Params group Heightfield `crease
  from`, `crease full`, `crease gain`; its version (`heightfieldCreasesVersion`) goes into the key whatever keeps them
  is kept by. The patch cuts the mesh's own triangles, split as each cell is, so a crease along either diagonal stays an
  edge. Moved by more than a cell, a fold falls differently in each row of the grid: what hangs out is a model
  of its own, over cells the heightfield gives finer (`fine`, `HeightfieldFine`): the mesh and the patch leave them out
  (the shifts' w says which), physics and `heightfieldHeight` keep the samples, and the scatter stands on their finer
  heights, which the heights' texture carries in rows under the samples (`heightfieldHeightsTexture`). `g_buffer_ground.vs` hands on no entity's words (0s, `sfe_words.glsl`).
- **The ground's height** (`systemsModule/Ground.h`, `SFE::Ground`): what every system asks the ground's height of, any
  thread. `laid(x, z)` is the scene's heightfields where their entities stand (`heightfieldHeight`, the triangles drawn
  and collided with; GroundSystem takes them with each scene), `at(x, z)` that and how far each owner says it has
  moved the ground there (`setMoved`: pressed in, dug, heaped) -- the game's marks (`GroundMarksSystem::heightAt`), which
  it gives the physics too, so what stands by `at` stands where the bodies meet the ground. What builds from a
  heightfield's own description (its mesh, the scene's placements as it is loaded) reads `heightfieldHeight` itself.
- **Land laid anew** (`SFE::Ground::relay`): a square of a heightfield's samples given other heights while the world
  runs -- a pit opened, a mound carted away, twenty times a second where it settles bit by bit. What is drawn (the
  pieces of the mesh it touches, the patch, the shadows), what bodies stand on, what grows there and `laid`/`at` all go by
  the new heights from their next frame or step; bodies asleep on it are woken. Whoever keeps something worked out from
  the ground listens (`onRelaid`): what was there and is now, and the square. The finer ground an application gave the
  physics there (`PhysicsSystem::setFineGround`) is dropped with it, to be given anew. Not where the field has shifts,
  diagonals or finer cells: those stay as they were. Nothing of it is kept: an application saves what it needs to lay
  it so again.
- **What goes through the ground** (`TerrainCollider::kGroup`): the collision group of every body the ground is made of, the
  heightfields' and the finer squares'. A body whose `GroupFilter` says no to it does not meet the ground and meets all else:
  a post dug in, a root.
- **Light through a thin sheet** (`MaterialComponent::translucency`, 0 none, 1 all): the share of the scattered light behind
  a surface that comes through it, which the engine never guesses, neither from the alpha nor from a name: a leaf, a blade,
  a sheet of paper say it, a chain-link fence cut out by its alpha as a leaf is does not. A glTF material says it as the
  format does (`KHR_materials_diffuse_transmission`, `diffuseTransmissionFactor`). Such a sheet (`thin()`: not where it
  bounds a body, `thick`) is lit from both its sides, keeps more of the sky's light among others like it (Params `AO/thin
  floor`), dims the sun behind it by the metres of it (`Shadows/thin through`) and casts a shadow with light in it
  (`Shadows/thin light`). What colour comes through is the application's (`SfeLitSurface::through`, the albedo by itself).
- **A place the sky is darker over** (a storm on one side of the scene, a canyon): `SfeLitSurface::skyLight` is what the
  sky's light on a surface, given back and mirrored alike, is multiplied by, set by where it stands in
  `sfeUserLitSurface`; the key light there is `sfeUserSunShadow`'s to take. The lamps are left as they are.
- **The sky** is the application's own: it sets the light (`LightSourceComponent`), what surrounds the scene
  (`Render::Environment::set`), its media (`MediumComponent`) and draws what it has of its own in passes of its own.
- **What stands over the scene** (`SkyCoverPass`, `SkyCoverRaysPass`, Params group "Sky cover"): the sky's light a
  point gets is the share of 18 rays up out of it that leave the map of what stands over the scene, weighed by the
  point's facing. The rule is one, `bin/shaders/sfe_sky_cover.glsl`, C++ and GLSL alike (`SkyCoverRule.h`), and which
  walked rays a pixel weighs is one more, `sfe_sky_cover_rays.glsl`. The rays are walked for every second pixel each
  way, every fourth from 2160 lines (`sfeHalfSizePixels`: as many as on a screen 1080 lines high) (`skyCover.rays`, RGBA32UI, 6 bits a ray) and the lighting weighs the up to four round each pixel that start
  within a metre of it; a pixel with none walks its own (`skyCover.own`): a tile's such pixels are found first and then
  walked together, so the few there are hold up none round them.
- **Work beside the drawing** (`PassEntry::beside`): a pass of dispatches alone may run on the graphics card's compute
  queue while the passes after it are drawn, where there is such a queue (Vulkan, Direct3D 12); elsewhere it runs in its
  place, and is written the same. Give the entry what it `gives` and the name of the first pass that reads it:
  `PassEntry::feature<MistPass>("Mist", on, { "mist.grid" }).beside("Media")`, put where all it reads is drawn (after
  `"SkyCoverRays"`: the scene's depth is there and the shadow maps are still to come). It takes no render pass and no
  blit, and an attachment it reads is made with `TextureUsage::Beside`. `Render`/compute queue turns it on; it is off,
  every such pass in its place, until an application has measured that it pays. It may beside passes that keep the
  vertices and the depth busy (shadow maps), not beside ones that shade much, and only where the work beside is done
  before the drawing gets to its reader: `Waits for the work beside` in the profile near 0. A card that other programs
  draw or compute on as well gives them its turn, some 2 ms, each time the drawing stops to wait. The engine's own (the
  ambient occlusion and the rays of the sky's cover, 0.5-0.8 ms in their place at 4K on an RTX 5080) take two to three
  times as long beside the shadow maps and slow those by half: the frame came out 0-0.2 ms shorter with the card to
  itself and 0.4-0.9 ms longer with another program on it.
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
  pass that asks for the name, freed with its last holder), what it needs only at times -- in a frame that has a drop to draw, a thing to outline -- in a
  `Render::WhileUsed` (`renderModule/WhileUsed.h`), which lets it go once unused for a while, and anything else it makes says why it stays (`always` of its description, `docs/gpu-memory.md`); its own named after its entry (`RenderPass::name()`), so an
  entry's are its own however many entries its class has; it binds no `Params` to its own fields. A pass that casts
  shadows implements `ShadowCasterPass` (`renderModule/renderPasses/RenderPass.h`), and the shadow pass finds it among
  the passes. The bridge command `passes` says which exist and what they hold.
- **Systems** (`core/DefaultSystems.h`, `SFE::Modules`): the engine's systems as bricks the application calls in its
  own order, and the frame's order: `Modules::schedule()` roots the engine's, and the application puts its own before
  them (`addRootSystemsBefore<PhysicsDrawSystem, ...>`) or ticks them at a rate (`addTickSystems<...>(rate)`).
  `FreeCameraController` (`systemsModule/systems/FreeCameraController.h`), made by `addFreeCamera()`, flies the camera
  until whatever takes the camera over turns it off. The wheel sets its speed; an application that holds the cursor itself has
  it turn with the mouse, no button held (`lookFreely`).
- **Another scene in a running one's place** (`core/Scenes.h`, `SFE::Scenes`): the application says once how its world is put
  together (`World::build`: the systems, the scene) and begins with `Scenes::begin`; `Scenes::ask(path)` from anywhere then
  takes the whole world down at the start of the next frame -- systems, entities, what listens to them -- and builds it anew
  round the other scene, the window, the device and the models, textures and shaders kept. `stays` may refuse (others are in
  the world), `leave` is the last of the old world, `entered` the first of the new. `World::scenes` names the scenes for a
  list; the files of `scenes/` come after them. By hand: the debug window Scene > Scenes, the bridge's
  `scene {"load": path}`.
- **What a file keeps of the world** (`core/WorldState.h`): a variable of a file or a function that holds something of the
  world that runs -- not a system's member, not a component -- is named to `SFE::WorldState` beside it, and is put back to
  what it was as the program started when the world is taken down for another. One left out goes on into the next world.
  What is worked out of a file or a model holds in every world and is not named. A system that starts a thread, sets a hook
  or adds itself to a list takes it back in its destructor.
- **Numbers** (`core/Params.h`, `SFE::Params`): one registry for the engine's numbers and the application's, by group
  and name, with a range and a help text; one numbers file the application names (`EngineConfig::numbersFile`), read
  before any system is made; a session layer (the bridge's `tweak`, the command line) that is never saved. A reset goes
  back to the file's value, or the code's where the file has none. The engine's code defaults are neutral: a look is
  the file's.
- **Slow work kept between starts** (`core/BinaryCache.h`, `core/CodeIdentity.h`): a file whose name is a hash of all the
  work follows from -- its inputs, and its code. The code is a constant the build makes: `sfe_code_identity(MyApp world
  ROOTS .. FOLLOW .. INCLUDES ..)` hashes the sources the work is written in and what they include within the folders
  named, and the groups of numbers those read; `CodeIdentity::of(CodeIdentity::world)` goes into the key. So a build that
  touched none of it finds what was kept, and one that did works it out anew. A scene filter's inputs
  (`propertiesModule/SceneFilter.h`) take it the same way.
- **What machines work out apart and must agree on** (`mathModule/PortableMath.h`, `mathModule/PortableRandom.h`,
  `SFE::Math::Portable`): the last bit of `std::sin`, `exp`, `pow` or `lerp`, and what `std::uniform_real_distribution` or
  `std::shuffle` make of a generator's numbers, is each system's library's own; these are the same to the bit on every
  system, and the engine's own math and Jolt are built on such. `sfe_code_identity(.. PORTABLE ..)` refuses to build work
  whose sources ask the library for them. Three things it cannot see, each for whoever writes the work: two draws in one
  expression or one call's arguments come in the compiler's order (a line each, or in braces); a hash table is walked over
  in its library's; `std::sort` leaves equals in its own (`std::stable_sort`). Whoever joins a session is told when what
  they made is not the host's: `NetworkSystem::setWorld`.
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
  `display`, `drawn`, `heard`, `hotPatch`, `materialPreview`, `meshLods`, `passes`, `pending`, `pixelCost`, `press`, `profile`, `record`,
  `reloadModels`, `reloadScene`, `reloadShaders`, `reloadTextures`, `scene`, `screenshot`, `setTransform`, `textures` and `tweak`,
  registered in `start()` after the application's (`addCommand`). A name registered twice
  is logged as a warning, and the later one stands.
- **Debug UI** (`debugModule/DebugPanels.h`): a bar of menus along the top of the screen and the windows opened from
  it. The application puts a window under a menu (`add(menu, title, draw, size)`), or an item that is no window of the
  list (`addSwitch`: the profiler, F2); menus go by name, a menu's items by name. Windows are closed until opened, and
  which are open is kept in `imgui.ini` with their places. A window that opens goes where it was left unless that is off
  the screen or over another window or over something drawn under the windows (`keepClear`: the frame's timings); then
  into the first free place down the left edge, then column by column (`place`). The bar's menu "Windows" lays the open
  ones out that way again (`arrange`) or closes them; Shift-drag docks one into another's tabs. Whether the debug UI is up at all:
  `setShown`. What is to be seen with the UI down too (a mode's state, a value just changed) is an overlay (`addOverlay`). A
  texture of the application's in a window is `ImGuiRHI::pictureOf`; letters ImGui's own font has none of (Cyrillic) come from
  `EngineConfig::debugLettersFont`.
- **Scene components** (`propertiesModule/ComponentSerializer.h`, `ComponentRegistry::add<T>()`): a component a scene
  file may carry, read and saved.
- **A scene over another** (`propertiesModule/SceneOver.h`): a scene file that says only what it has other than another:
  `"Over"` names it, `"Keep"` which of its children are taken, by id, and `"Children"` are laid over those of the same id
  member by member (`null` takes one out, a list stands in the place of a list). A small place of a big land for a look at
  one thing, with nothing of the big one written twice.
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
- **Actions** (`core/Input.h`, `SFE::Input`): what the player does, heard by name ("use", "jump"), never by key. An
  application declares its actions and names its controls' file (`EngineConfig::controlsFile`: `{"use": ["E"]}`), so a
  key is changed in one place. A `Listener` hears the actions it names; one that `take`s an action has its controls to
  itself (the highest of rank), one that takes everything has all of the input (a menu over the game), the letters
  typed too (`onCharacter`); what the others held is told let go. Held actions are read from any thread (`held`, `axis`); the bridge's `controls` lists them.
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
  frame's time, the animation clock, `Clocks`), `Fields::takeFrame` (the fields) and `Render::Environment::takeFrame` (the environment's newest bake), the
  graphics settings (`RenderSystem::graphicsSettings` as Params and the Graphics panel set them, `RenderData::graphics`
  the frame's copy), the channels (`EntityUser::stage`, `UserFrameSet::stage`: what the systems write after goes to the
  next frame; what a pass's `prepare` writes to the block, to its own) -- and the device's thread reads the copies.
  What it writes for the main thread, the frame's timings (`RenderDebugInfo`), the main thread reads in the copy taken
  as it waits (`RenderDebugInfo::shown`). A scene loaded or reloaded and a new display wait for the device's frame
  first. While it records the frame the world is closed to it (`core/WorldGuard.h`): an `ECSHandler` access from it,
  but for `getSystem<RenderSystem>`, is logged to `sfe_fatal.log` with its stack, once a place. Entities are destroyed on the main thread only: a
  physics step or a task hands it the ids, and one destroyed elsewhere is logged there the same way (`Core::init`,
  the registry's destroy listener). A scene listener that
  makes or fills what the device holds subscribes with `PropertiesModule::ToldOn::Device`.

Deliberately not offered, since no second application asks for them: replacing an engine system with a subclass,
rooting systems after the engine's, a `start()` of each system, a table of physics layers an application extends.
