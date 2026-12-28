# Meshes streamed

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
  from its box's nearest point less the textures' lead, on the screen the levels are picked by (`sfe_lod.glsl`); the level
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
