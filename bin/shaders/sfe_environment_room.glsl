#ifndef SFE_ENVIRONMENT_ROOM_GLSL
#define SFE_ENVIRONMENT_ROOM_GLSL
// The environment as it is mirrored at a place in its room (Render::Environment::Room): what the maps hold was seen from
// `eye` and stands on the walls of the box from `low` to `high`, so a ray from `at` along `dir` is followed to its wall and
// the maps are asked for that place as the eye saw it. Without a room (eye.w 0), or from outside it, what they hold is as far
// as the sky, and the way is the ray's own. Of no unit length: a cube's lookup asks none.
vec3 sfeRoomed(vec4 eye, vec4 low, vec4 high, vec3 at, vec3 dir) {
    if (eye.w < 0.5 || any(lessThan(at, low.xyz)) || any(greaterThan(at, high.xyz))) {
        return dir;
    }
    vec3 along = mix(vec3(-1.0), vec3(1.0), greaterThanEqual(dir, vec3(0.0))) * max(abs(dir), vec3(1e-6));
    vec3 far = max((low.xyz - at) / along, (high.xyz - at) / along);
    return at + dir * min(far.x, min(far.y, far.z)) - eye.xyz;
}
#endif
