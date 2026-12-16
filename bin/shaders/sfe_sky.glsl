#ifndef SFE_SKY_GLSL
#define SFE_SKY_GLSL

// Environment block shared by background, lighting, and application passes.
#define SFE_SKY_PARAMS \
    mat4 invViewProj;  /* the inverse of the projection by the camera's turn alone: a point from the eye */ \
    vec4 toSun;        /* xyz towards the sun, w cloud coverage */ \
    vec4 sunColor;     /* rgb sun radiance reaching the ground, w seconds for the cloud drift */ \
    vec4 cameraPos;    /* xyz, w sky brightness per unit of sun */ \
    vec4 wind;

// The sky's radiance towards `dir` for this frame's sun, per unit of sky brightness, from the texture
// Atmosphere::skyTexture bakes: marching the atmosphere for every pixel cost a pass as much as all its other work.
vec3 sfeSkyRadiance(sampler2D skyLut, vec3 dir) {
    dir = normalize(dir);
    vec2 uv = vec2(atan(dir.z, dir.x) / 6.2831853 + 0.5, sqrt(clamp(dir.y, 0.0, 1.0)));
    return textureLod(skyLut, uv, 0.0).rgb;
}
#endif
