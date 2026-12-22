#ifndef SFE_OUTLINE_GLSL
#define SFE_OUTLINE_GLSL
// The glow round what is outlined (g_outline.fs): the mask summed over taps kSfeGlowStep pixels apart, kSfeGlowTaps either
// side across and down, so it reaches kSfeGlowTaps * kSfeGlowStep pixels past the mask; g_outline.vs draws it only there.
const int kSfeGlowTaps = 4;
const float kSfeGlowStep = 2.0;
#endif
