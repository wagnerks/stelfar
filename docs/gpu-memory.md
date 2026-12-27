# What the engine holds on the graphics card

**Looking at it.** The bridge command `passes` gives `memory` (MiB by kind: `textures`, `targets`, `depth`, `meshes`,
`buffers`; beside them `host`, buffers the driver keeps in the computer's own memory, and `reserved`, what was taken from
the driver in blocks, which is what the system counts), `buffers`, the largest first by the name they were made with
(`BufferDesc::debugName`: give one to every buffer), and `scene`, how far the entities' ids go: the tables by entity are
that long. Counted by the RHI as each is made and let go (`RenderHardwareInterface::gpuMemory`, `bufferGroups`), on
every backend, and tested so (`tests/RhiResourceTests.cpp`).

**How large a buffer is made** (`src/renderModule/BufferRoom.h`). A buffer cannot be made longer: a longer one is
another, with all of the first put into it, so one that grows is made with some to spare.
- One that only grows as things are added (a table by entity, the scene's trees): `roomWithSpare`, a quarter over what is
  needed. Not doubled: a table a little over a power of two would stand half empty.
- One whose need goes up and down with what is on the screen: a `BufferRoom`, which grows at once and gives back what has
  stood empty for some hundreds of frames.
- What only the GPU writes and reads within a frame is one buffer for all the frames in flight, with a barrier before the
  frame's first write. Only what the CPU writes or reads needs one for each frame.

**Where things stood the frame before** (`src/renderModule/MovedTransforms.h`, `sfe_model_before.glsl`). A pixel's motion
needs its object's matrix of the frame before. It is kept of those that move this frame alone, a place each, and a word
an entity says which: `sfeModelBefore(entity)` in a shader gives the one or, of a thing that stands, its matrix now. A
matrix takes its entity's place in the table of matrices only inside the frame's command list, after the one there has
been copied out; one of an entity new this frame, or of a table just made anew, is written straight in and has no motion.
