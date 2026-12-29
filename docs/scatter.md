# Things scattered over the ground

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
  with one in its place; the layers' models are loaded as the first of them comes, so a world without a field loads none.
  A layer's density tuned (`Scatter::setSpacing`) or the rules changed (`Scatter::placeAgain`)
  places everything again and bakes the map again: an application that hands its hooks data as it takes a scene asks
  for it then, whichever of the two heard of the scene first.
- **Its hooks.** Shaders of the content's of the same names stand in for the engine's (`sfe_user_scatter_*.glsl`,
  their files say what each is given), each with the application's frame data (`UserFrameSet`): the map of the whole
  field (`sfeUserScatterMap`, four numbers a point, baked once and read back: a layer's chunk none of its `grows`
  channels reach is never placed; read by `sfeScatterMap`, and on the CPU for the far ones, going between the four
  texels round a point, never one texel held over its whole square, which edged what grows by it in squares), a cell's things (`sfeUserScatterGrow`: where each is rooted, its scale, turn,
  shade, model and word, by `sfeScatterPut`), whether a thing shows now (`sfeUserScatterShown`), its pose this frame
  (`sfeUserScatterPose`: two vec4s of the application's own after the engine's), a vertex as the pose moves it
  (`sfeUserScatterVertex`, told where its blade or leaf is rooted, `ScatterRules::cardFeet`) and the colour of its surface
  (`sfeUserScatterSurface`: a solid thing is one lit surface among others to the lighting, here it is still what grows). The engine's own grow nothing.
- **Placed by chunks.** A layer's chunks of 16 metres in reach are placed on the GPU (`scatter_place.cs`), nearest
  first, `Scatter/placePerFrame` a frame, into a slot of one pool as big as the chunk's band keeps: the first band
  out to twice where the layer's things start to thin, each further one twice as far, keeping a quarter as many
  (`ScatterRules::band`, `worthPlacing`, `bandRoom`). A chunk is placed again when it comes nearer than its band or
  two bands further off; a prop with a collider (`ModelComponent::collider`) keeps its footprint clear: mesh by mesh, the
  rectangle round its box's corners laid on the ground, along the model's axis that lies flattest (a side of the box
  taken alone lies along nothing where the box is flat across it, a sign's board, and held a strip through the field).
- **Drawn.** Each frame the things of the chunks in view are sorted on the GPU into lists by shape and level, the
  eye's and each cascade's (`scatter_cull.cs`), posed (`scatter_pose.cs`) and drawn by indirect draws into the
  G-buffer and the sun's cascades. A thing is drawn while it stands `Scatter/reachPixels` tall on a screen 1080 lines
  high, shrinking away over the last of its reach (`fadeFrom`); under `fullPixels` fewer of its kind stand for the rest,
  each grown for them (`ScatterRules::thinned`): the same share of the ground covered, the triangles falling with the
  square of the distance. Into a cascade a thing goes where it spans `shadowTexels` of its texels and its shadow falls
  within `shadowSeen` metres of the eye's view.
- **A layer that tiles the ground** (`Layer::tiles`: a lawn's turf, a carpet of grass or moss) has each of its models as
  wide as its cells are apart, one a cell, none thinned, its level by its model's own height. Its scale is its height,
  and that may go by the point of its cell (`sfeUserScatterTileShare`, the vertex hook's), its edge running as the place
  does rather than round its squares: put taller it is drawn taller; put shorter at a point, by the application or as
  it shrinks away at its reach, it is drawn shorter there down to `Scatter/tileFlattest` of its height, its blades
  leaning flatter, and shorter than that it sinks into the ground by the rest (`scatter.vs`). Squashed to nothing its leaning blades
  would lie flat at their whole length on the ground, seen wherever the ground drawn dips under the field's heights;
  sunk from any height, short grass would be the tips of tall grass. 1 (the default): it only sinks.
- **The far ones.** One layer (`Layer::skyline`) goes on past its reach where the ground meets the sky: the line found
  on the workers from the field's heights and what the application says stands over them (`Scatter::skyline`'s
  `StandsOver`, a forest's crowns), the cells near it on lattices twice as coarse each doubling of the distance
  (`ScatterRules::representative`, `rank`, `lasts`), what grows in each the application's (`SkylineGrows`, from the
  map read back), out to `Scatter/farReach`. Both callbacks are called on the workers, taken anew as each march starts:
  what they read is the application's own copy, which it sets anew with them as it takes a scene.
- **Looking at it.** The bridge's `scatter` counts what the last frame drew by zone (every card, the biggest, the
  fewest, thinned, shrinking away, far), the chunks, the pool and the shadows, and each layer's distances;
  `{"zones": true}` (`Scatter/zones`) draws each thing in its zone's colour. The panel World/Scatter shows the same.
