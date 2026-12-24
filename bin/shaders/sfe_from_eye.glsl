#ifndef SFE_FROM_EYE_GLSL
#define SFE_FROM_EYE_GLSL
// Where a point is on the screen, told from the eye rather than from the world's middle (needs the SharedMatrices block as
// `matrices`). A kilometre out, a world position times a view matrix is a sum of numbers near a thousand, whose last digit is
// a twentieth of a millimetre: what is held a hand's breadth from the eye then shakes by about a pixel as the eye goes, each
// thing in a way of its own. Taken from the eye first, the big numbers cancel exactly, and what is left turns with the view.
#include "sfe_render_matrices.glsl"

// `pv` one of the block's (PV, PVNoJitter, prevPVNoJitter), `fromEye` the point less that frame's eye (matrices.eye or
// eyeBefore). A model's point: (model[3].xyz - eye) + mat3(model) * point, never through its world position.
vec4 sfeClipFromEye(mat4 pv, vec3 fromEye) {
    // The view without its move: what the projection makes of the eye's own place stands in the last column.
    pv[3] = matrices.projection[3];
    precise vec4 clip = pv * vec4(fromEye, 1.0);
    return clip;
}

#endif
