#ifndef SFE_USER_SCATTER_SURFACE_GLSL
#define SFE_USER_SCATTER_SURFACE_GLSL
// A hook of scatter.fs (Render::Scatter): the colour of a thing's surface into the G-buffer. An application stands in for
// this file with one of the same name in its content's shaders/. It is included at file scope after sfe.glsl,
// sfe_scatter.glsl and the shared matrices (`matrices`, set 0 binding 5), so a body here reads its arguments, those, and
// its own frame data in the user frame set, set 3, bindings 40-95 (UserFrameSet.h).
//
// sfeUserScatterSurface is given the point in the world, whether its shape is solid (a surface, its material
// single-sided) or cards, whether light comes through it -- what does is told apart again in the lighting (sfeIsThin,
// sfeUserLitSurface), a solid thing is there one lit surface among others, and here still what grows -- and its colour,
// linear, its texture's, its kind's and its pose's together.
//
// The engine's own: as it is.
void sfeUserScatterSurface(vec3 world, bool solid, bool thin, inout vec3 colour) {
}
#endif
