#ifndef SFE_USER_MEDIUM_GLSL
#define SFE_USER_MEDIUM_GLSL
// A hook of media.fs: a medium of the application's own along the view ray, besides the scene's MediumComponents, for
// a density no shape of theirs gives (fumes over foul water, smoke a map lays out). An application stands in for this
// file with one of the same name in its content's shaders/. media.fs includes it at file scope after all its own
// declarations and before main, so a body here may read everything media.fs declares: its MediaBlock `fog`, the shared
// matrices (their wind), the scene depth and the helpers of sfe.glsl. It may declare its own frame data in the user
// frame set, set 3, bindings 40-95 (UserFrameSet.h), which every pipeline compiling this hook lays out and binds.
//
// sfeUserMedium is given the camera's position, the ray's unit direction and how far along it the pass looks (metres up
// to whatever the pixel shows, or the background's distance). It returns the medium's optical depth along that stretch,
// and writes the colour the light scattered in it is multiplied by and its phase's anisotropy, on every path. The pass
// lights it as it lights the scene's media.
//
// sfeUserMediumLight, given the same, returns what the light every medium along that stretch scatters is multiplied by, the
// scene's and the application's own alike: under 1 where something the pass knows nothing of keeps the light from the air
// there (clouds of the application's own over a part of the land), which would else glow as bright as in the open.
//
// The engine's own: no medium, and all of the light.
float sfeUserMedium(vec3 camera, vec3 dir, float rayLength, out vec3 colour, out float anisotropy) {
    colour = vec3(1.0);
    anisotropy = 0.0;
    return 0.0;
}
vec3 sfeUserMediumLight(vec3 camera, vec3 dir, float rayLength) {
    return vec3(1.0);
}
#endif
