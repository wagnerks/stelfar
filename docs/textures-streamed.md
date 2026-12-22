# Textures streamed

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
  without `measured`) holds its textures whole, and so does a `TextureStreaming::Held` of textures. A `Held` of
  materials (`Drawn`: an impostor's bake, which waits for `ready()`) holds them only as finely as the pixels it draws them
  at show them, whatever the budget, and lets go of them once drawn. `stream` off holds every one whole, and a model's textures are then read whole as they load.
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
