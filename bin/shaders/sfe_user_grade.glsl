#ifndef SFE_USER_GRADE_GLSL
#define SFE_USER_GRADE_GLSL
// The tonemap's hook (sfe_tonemap.glsl, for post.fs and post_tonemap.fs): an application's own grade of the finished
// picture -- its lights and its shade tinted, its colour drained, by whatever the application goes by (an hour, a place,
// a state of the one who looks). An application stands in for this file with one of the same name in its content's
// shaders/. It is included at file scope after sfe.glsl, sfe_post.glsl and sfe_tonemap.glsl's textures, so a body here
// reads `params` (SfePostBlock: params.keyHeight, how high the key light stands), and its own frame data in the user
// frame set, set 3, bindings 40-63 (UserFrameSet.h), which every pipeline compiling this hook lays out and binds.
//
// sfeUserGrade is given a pixel in AgX's own space, 0 to 1 and display-encoded, exposed and with the settings' contrast,
// its luminance `luma`, and the settings' saturation. It may change the colour and the saturation: the tonemap then takes
// the colour that many times as far from `luma`, clips it and turns it back to display. Called for every pixel twice (the
// picture, and its neighbours for the sharpening), so it goes by nothing but these and the frame's data.
//
// The engine's own: as the settings grade it.
void sfeUserGrade(float luma, inout vec3 color, inout float saturation) {
}
#endif
