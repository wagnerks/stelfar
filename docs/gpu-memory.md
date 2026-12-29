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
  needed, of a table of hundreds of thousands 64 Ki things or a sixteenth. Not doubled: a table a little over a power of two would stand half empty.
- One whose need goes up and down with what is on the screen: a `BufferRoom`, which grows at once and gives back what has
  stood empty for some hundreds of frames.
- **What is large has memory of its own.** A buffer or a texture of a MiB and more is an allocation of its own (Vulkan:
  `allocationOfItsOwn`, `rhi/VulkanRHIResources.cpp`; Direct3D 12 always), given back to the driver the moment it goes.
  Small ones share blocks, given back once empty. `reserved` well over the sum of the kinds in `memory` means blocks held
  by a few small things.
- What only the GPU writes and reads within a frame is one buffer for all the frames in flight, with a barrier before the
  frame's first write. Only what the CPU writes or reads needs one for each frame.

- The same for the pictures a frame is drawn into: the G-buffer is one, each frame drawing it anew once the one before
  has been read. The scene's picture is two, handed to and fro (`Resources::nextPicture`): a pass that draws it anew from
  the one before (the skin's light, the bounced light, the depth of field, the tonemap) or needs a copy of it to read (the water, the glass,
  the drops) takes the one that is not the frame's now. A picture of a pass's own is only for what outlives the frame
  (the temporal resolve's history).

**What few vertices have is not kept for all** (`VertexStreams`). A vertex is 40 bytes in two streams: where it is and
what of it is cut out (32), how it is turned (8). How it hangs from bones is a place in a list where each way of hanging
stands once (`SkinList`, `sfe_vertex_skin.glsl`): a stiff part of thousands of vertices on one bone has one.

**Where things stood the frame before** (`src/renderModule/MovedTransforms.h`, `sfe_model_before.glsl`). A pixel's motion
needs its object's matrix of the frame before. It is kept of those that move this frame alone, a place each, and a word
an entity says which: `sfeModelBefore(entity)` in a shader gives the one or, of a thing that stands, its matrix now. A
matrix takes its entity's place in the table of matrices only inside the frame's command list, after the one there has
been copied out; one of an entity new this frame, or of a table just made anew, is written straight in and has no motion.

**A map over the whole land** (`src/renderModule/TiledMap.h`, `sfe_tiled_map.glsl`). Numbers laid over a large square, most
of which says nothing (its ways, how its vertices are moved), go through `tiledMap`: tiles of 32 texels, one of each kind
there is, and a table of which goes where. The shader finds a texel's place and reads what was given, exactly.

**Nothing stays unused** (`src/renderModule/WhileUsed.h`). The rule for whatever is made on the device: it is let go of once
nothing has used it for `Memory/idleSeconds` (20) and made anew by the next to ask. What must stay says why, where it is
made: `always` of its description (`TextureDesc`, `BufferDesc`), a few words -- "read every frame", "how the grass lies, told
nowhere else". What was made with neither is an error in the log, by its name, in the first seconds it is there
(`madeForGoodUnsaid`; under 64 KiB is not asked). `passes` gives each buffer's `kept` (with `{"textures": true}` each
texture's), the reason or `released when idle`.
- `WhileUsed<T>`: a thing a pass makes and asks for with `use`: the drops' field and the picture behind it, the outlines, the
  glass's bends, the impostors' workshop, the lamps' shadow maps (as many as the lamps in view have faces, by a
  `BufferRoom`); in an application its own of the kind.
- `IdleKept`, its base: for a thing that makes its parts itself, a piece at a time: a view's lists (`GpuScene::View`), those
  of a lamp gone out let go of. What is made there is marked by a `ReleasedWhenIdle` in the function that makes it.
- What is never idle as a whole but holds more than is used -- an atlas, an array of pictures -- is made of the size of what
  is in it, and made anew as that changes: the new one filled on the device or on a worker, its contents traded for the
  old one's under the same handle (`exchangeTextures`), so whoever holds the handle need not know. The far copies'
  impostors do so (`SceneImpostors::fitAtlas`: as many layers as places are given in, sixteen to spare); an
  application's array of pictures by `TextureHandler::makeTextureArray` (a worker) and `changeTextureArray`, its
  shaders told by a table of the frame which layer holds what (which goes with the trade when both are written in one step
  of the main thread).
- `passes` lists them by name (`whileUsed`: how many there are, how many are made, how long the last used has stood idle).

**The computer's own memory** goes by the same rule. Windows counts what is held on the card in a process's private bytes
too, so each MiB let go of there is let go of twice. Besides: chunks of the upload ring nobody has taken from for some
hundreds of frames go back (`UploadArena`), a shader's text is not kept once it is compiled (a hash of it is:
`shaderTextKey`), texels made by code are made again when the device is, not kept for it. A model's whole mesh stays on the
CPU: its levels of detail, its colliders and its poses are made from it as they are asked for. But its vertices lie packed
there (`VertexList`, `src/assetsModule/modelModule/VertexList.h`: meshoptimizer's codec, lossless), as its cache file has
them, from the moment a `Model` is made: `read()` gives them unpacked for as long as what it gives is held, the last 32 MiB
read staying a while; `edit()` gives them to write, loose until `pack()`. A recording is decoded as it is asked for
and let go of a minute after nothing asks (`Audio/keepDecoded`, `AudioSystem::residentOf`). A long list copied from one
place into another and only read there is one list (`SharedArray`).

**A thing there are hundreds of thousands of** (a map's trees and litter, `GpuScene::place`) is written down once. Its place
is `GpuScene`'s to keep (`Placed`, 60 bytes: a matrix without the row that is always the same, `Affine`), and whoever else
wants it -- the cells far copies are drawn by, the scene's tree, the matrices going up -- asks there (`placedTransform`,
`SceneAggregates::PlaceOf`); what follows from it, the box in the world, is worked out where it is wanted. What few of them
have (a reach, words of their own, a pose) lies in a table of those that have it, by number: `Paged` (`src/core/Paged.h`),
whose room is made a page of a thousand numbers at a time and given back with the last one on a page, so it is neither as
long as the largest number nor copied into a larger one as it grows.

**What the driver holds for us** is in no list of ours: `memory.taken` and `memory.takenHost` of `passes` are what the
system says the whole process has on the card and in the memory the card reads. Under Vulkan, in a game started with
`SFE_ALLOCATION_TRACE=1`, `driver` lists what the driver took by what it was for (`rhi/VulkanMemoryReport.h`), and which
pipelines it took a MiB or more to make. Two things were most of it:
- **A shader's own array read by a number worked out as it runs** (`vec4 texels[16]; ... texels[i]`) does not fit in
  registers: each thread gets memory for it, and the driver sets that aside for every thread the card can run at once --
  about 4 MiB for each 32 bytes on a card of 129 thousand --, as much as the hungriest pipeline made wants, from when it is
  made until the device goes, run or not. In a compute shader such an array is `shared`, or is not there: values gone
  through as they are read, a mask in place of a table. Packing BC7 took 98 MiB so, measuring the impostors 35.
- **DLSS** is a library with a device of its own beside ours: 150-260 MiB of the process. It is started when the picture is
  first drawn up by it and shut down once it has stood idle, by the rule above (`RenderHardwareInterface::useUpscaler`,
  `TAAPass`); the engine's own resolve draws while it starts.

No `VkPipelineCache` is kept: the driver has its own on the disk, and one of ours held every pipeline a second time.

**What holds the computer's memory.** The bridge's `allocations {"path": a file}` writes how much each heap of the process
has in use and given back but kept; in a game started with `SFE_ALLOCATION_TRACE=1` in its environment also the places in
the code that hold it, largest first, by a sample of the allocations, and how much each library of the process holds, the
driver's and the system's too, pages taken past the heaps with them (`src/core/AllocationTrace.h`; Windows only, a start
under it is slower). The first start after shaders changed holds more: the driver compiles them. Measure the second.

Models' textures and meshes come and go by their own plans, by what the screen asks of them (`TextureStreaming`,
`MeshStreaming`). A pass off, and the screen targets it holds, go at once.

**Pictures** are kept in blocks (BC7, BC4), a quarter of their pixels or less: from a file `TextureHandler::loadTexture`
(`Compressed`, `Streamed`), made in memory `TextureHandler::compressedLevels`, made on the GPU packed there by a compute
shader (`bin/shaders/sfe_bc7.glsl`) into an RGBA32UI texture, a texel a block, and copied into the compressed one
(`cmdCopyTexture`).
