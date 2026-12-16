#ifndef SFE_TRANSMISSION_GLSL
#define SFE_TRANSMISSION_GLSL
// TransparentLayer takes colour before each layer. SceneDepth is the opaque
// snapshot in [0,1], with 1 for the background, even during a depth prepass.
layout(SFE_SET(0, 6)) uniform sampler2D sceneCopy;
layout(SFE_SET(0, 12)) uniform sampler2D sceneDepth;
#endif
