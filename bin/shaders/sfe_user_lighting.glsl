#ifndef SFE_USER_LIGHTING_GLSL
#define SFE_USER_LIGHTING_GLSL
// The lighting pass's hooks (deferred_shading.fs): where an application changes the light of what is drawn. An
// application stands in for this file with one of the same name in its content's shaders/; these, the engine's own,
// change nothing.
//
// deferred_shading.fs takes this file once, at file scope, after all its declarations and before its main: a copy may
// read every one of them (the PushConstants block pc, the G-buffer's and the IBL's samplers, matrices, the sun's
// shadow, sfe.glsl and sfe_pbr.glsl), and may declare its own frame data in the user frame set, set 3, bindings 40-63
// (UserFrameSet.h), which every pipeline compiling this hook lays out and binds. A copy cannot take this file in by its
// name: the name leads to the copy itself.

// What the surface at the world position FragPos is lit with (SfeLitSurface, deferred_shading.fs, which says what each
// of its numbers is and how it comes). Called once a pixel, before anything reads them: the sun's and the point lights'
// direct light, the ambient light, the sheen, the light under the skin and the debug view of the albedo all take what it
// hands back; `ground` is only told. The G-buffer itself keeps what it has (the reflections on the screen read that). A
// look the application gives its materials wherever they lie -- dark things matt, cloth and dust catching a soft light --
// is a rule here.
void sfeUserLitSurface(vec3 FragPos, inout SfeLitSurface surface) {
}

// The sun's shadow over the surface at the world position FragPos (Normal its normal) as the lighting takes it, 0 lit and
// 1 in shadow: `cascades` is theirs (SunShadowPass's mask), which fades out past the last of them. Called once a
// pixel, after sfeUserLitSurface and before the sun's light is shaded: the direct light and how far the ambient dims with
// it (sfeSunReaching) both take what it hands back. An application can carry a shadow of its own on where the cascades
// do not reach (a coarse one of the land and of what stands on it, far off).
float sfeUserSunShadow(vec3 FragPos, vec3 Normal, float cascades) {
    return cascades;
}

// The colour of the pixel once lit, with whatever is in the air between the eye (pc.viewPos) and FragPos
// over it: V is the unit vector from FragPos towards the eye, Depth how far FragPos is along the view. Called after
// sfeUserLitSurface of the same pixel (so what that keeps in a variable at file scope is there to read), and not in a
// debug view. The outlines go over what it returns.
vec3 sfeUserAir(vec3 color, vec3 FragPos, vec3 V, float Depth) {
    return color;
}

// The colour of the pixel with an outline over it (OutlineComponent): `outline` is how much of one there is here, 0 none
// to 1. Called last of a pixel's, not in a debug view.
vec3 sfeUserOutlined(vec3 color, float outline) {
    return color + vec3(outline);
}

#endif
