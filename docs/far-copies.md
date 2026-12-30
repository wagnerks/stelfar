# Copies drawn at any distance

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
  back and logs where it differs from the CPU's (`SceneAggregates::walk`). Every pass that culls for a view -- the copies
  drawn one by one (`gpu_cull.cs`), the glass, the tree's walk, the clusters -- reads the view and the depth pyramid as
  one block and puts a box or a sphere to the same tests (`sfe_view_cull.glsl`: in the view's planes or spheres, in reach,
  large enough for a cascade, no speck, behind the pyramid), each by that rule; the scatter's cull takes its planes' test
  from it too. What they read of a copy -- its transform, bones, records, its draws' commands and its box in the world,
  a skinned copy's by its pose -- is `sfe_scene.glsl`, as the streaming's measure and the vertex shaders read it.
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
  into its place in the atlas), `Geometry/impostorBakes` (2) a frame. The atlas is at the most `impostorLayers` (128, a MB each, as many
  there as places are given in and sixteen to spare, `fitAtlas`: BC7, packed on the
  GPU as they are made, `impostor_pack.cs`, `sfe_bc7.glsl`: a frame read once by a work group, every level packed from
  what it read; `impostors drawn` and `impostors measured and packed` of the profile, at the most 1.2 and 1.4 ms) layers of 512x512, 16 cells each; a shape's place is a whole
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
- **Specks.** A copy fewer than `Geometry/leastPixels` (2) pixels of the picture across, from its nearest point, is not
  drawn in the camera's views in any form, and a cell of the tree whose largest copy is so small even at the cell's
  nearest point is not walked into (`sfeSceneSeenAcross` from the box's nearest point, `sfe_view_cull.glsl`'s
  `sfeViewSeenAcross` for every cull on the GPU, `SceneTree`'s on the CPU): it would cost its whole mesh's vertices, or a cell's
  walk and voxels, for a speck. So an application gives small things no distance of their own to save their cost. Its shadow is the cascades' (their `minTexels`).
- **The error budget.** `Geometry/budgetMs` (0, off: the errors as set, the mode every comparison is made in) is the
  GPU's milliseconds the passes drawing the scene's views (Geometry, CascadedShadow, ShadowMaps, SkyCover, PointLight) may take.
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
