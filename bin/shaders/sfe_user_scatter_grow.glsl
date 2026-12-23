#ifndef SFE_USER_SCATTER_GROW_GLSL
#define SFE_USER_SCATTER_GROW_GLSL
// A hook of scatter_place.cs (Render::Scatter): what a cell of a layer's grid grows. An application stands in for this
// file with one of the same name in its content's shaders/. It is included at file scope after all scatter_place.cs
// declares, so a body here reads the field (sfeScatterGround, sfeScatterLocal, sfeScatterOnField), the application's
// map of it (sfeScatterMap), the props the things keep off (sfeScatterCovered), the layer's kinds and models
// (sfeScatterKinds, sfeScatterModel, sfeScatterKindHeight, sfeScatterModelHeight), the cell's own random numbers
// (sfeScatterRandom, sfeScatterHash, sfeScatterPoint) and the helpers of sfe.glsl and sfe_scatter.glsl. It may declare
// its own frame data in the user frame set, set 3, bindings 40-71 (UserFrameSet.h), which the pipeline compiling this
// hook lays out and binds.
//
// sfeUserScatterGrow is given the cell and puts its things with sfeScatterPut, at most the layer's perCell of them
// (more are dropped).
//
// The engine's own: a thing of a random kind at a random point of each cell on the field, out of the props, on the
// ground as it is, turned at random.
void sfeUserScatterGrow(inout SfeScatterCell cell) {
    vec2 world = sfeScatterPoint(cell, 1u, 2u);
    vec2 local = sfeScatterLocal(world);
    uint kinds = sfeScatterKinds(cell.layer);
    if (kinds == 0u || !sfeScatterOnField(local) || sfeScatterCovered(cell, world)) {
        return;
    }
    float slope;
    float ground = sfeScatterGround(local, slope);
    uint kind = sfeScatterHash(cell, 3u) % kinds;
    sfeScatterPut(cell, vec3(world.x, scatter.field.y + ground, world.y), 0.8 + 0.4 * sfeScatterRandom(cell, 4u),
        sfeScatterRandom(cell, 5u) * 6.2831853, 1.0, sfeScatterModel(cell, kind, 6u), 0u);
}
#endif
