# What the engine holds on the graphics card

**Looking at it.** The bridge command `passes` gives `memory` (MiB by kind: `textures`, `targets`, `depth`, `meshes`,
`buffers`; beside them `host`, buffers the driver keeps in the computer's own memory, and `reserved`, what was taken from
the driver in blocks, which is what the system counts), `buffers`, the largest first by the name they were made with
(`BufferDesc::debugName`: give one to every buffer), and `scene`, how far the entities' ids go: the tables by entity are
that long. `{"textures": true}` lists every texture by name too. Counted by the RHI as each is made and let go (`RenderHardwareInterface::gpuMemory`, `bufferGroups`), on
every backend, and tested so (`tests/RhiResourceTests.cpp`).

**How large a buffer is made** (`src/renderModule/BufferRoom.h`). A buffer cannot be made longer: a longer one is
another, with all of the first put into it, so one that grows is made with some to spare.
- One that only grows as things are added (a table by entity, the scene's trees): `roomWithSpare`, a quarter over what is
  needed. Not doubled: a table a little over a power of two would stand half empty.
- One whose need goes up and down with what is on the screen: a `BufferRoom`, which grows at once and gives back what has
  stood empty for some hundreds of frames.
- **What is large has memory of its own.** A buffer or a texture of a MiB and more is an allocation of its own (Vulkan:
  `allocationOfItsOwn`, `rhi/VulkanRHIResources.cpp`; Direct3D 12 always), given back to the driver the moment it goes.
  Small ones share blocks, given back once empty. `reserved` well over the sum of the kinds in `memory` means blocks held
  by a few small things.
- What only the GPU writes and reads within a frame is one buffer for all the frames in flight, with a barrier before the
  frame's first write. Only what the CPU writes or reads needs one for each frame.

**Where things stood the frame before** (`src/renderModule/MovedTransforms.h`, `sfe_model_before.glsl`). A pixel's motion
needs its object's matrix of the frame before. It is kept of those that move this frame alone, a place each, and a word
an entity says which: `sfeModelBefore(entity)` in a shader gives the one or, of a thing that stands, its matrix now. A
matrix takes its entity's place in the table of matrices only inside the frame's command list, after the one there has
been copied out; one of an entity new this frame, or of a table just made anew, is written straight in and has no motion.

**A map over the whole land** (`src/renderModule/TiledMap.h`, `sfe_tiled_map.glsl`). Numbers laid over a large square, most
of which says nothing (its ways, how its vertices are moved), go through `tiledMap`: tiles of 32 texels, one of each kind
there is, and a table of which goes where. The shader finds a texel's place and reads what was given, exactly.

**There only while it is used** (`src/renderModule/WhileUsed.h`). A thing on the device either is always there, and is held
plainly (`Held`), or is there while something asks for it: `WhileUsed` makes it at the first ask, lets it go once nothing
has asked for `Memory/idleSeconds` (20), and makes it anew at the next. What does not go into every frame is held so: the
drops' field and the picture behind it, the outlines, the glass's bends, the picture behind water and glass, the impostors'
workshop; in an application its own of the kind. `passes` lists them (`whileUsed`: whether each is there, and how long it has
stood idle). Always there: what every frame reads (the G-buffer, the shadows, the terrain's maps, the scene's tables). Models'
textures and meshes come and go by their own plans, by what the screen asks of them (`TextureStreaming`, `MeshStreaming`).

**Pictures** are kept in blocks (BC7, BC4), a quarter of their pixels or less: from a file `TextureHandler::loadTexture`
(`Compressed`, `Streamed`), made in memory `TextureHandler::compressedLevels`, made on the GPU packed there by a compute
shader (`bin/shaders/sfe_bc7.glsl`) into an RGBA32UI texture, a texel a block, and copied into the compressed one
(`cmdCopyTexture`).
