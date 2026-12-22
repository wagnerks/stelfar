#ifndef SFE_SURFACE_PLANE_GLSL
#define SFE_SURFACE_PLANE_GLSL
// Whether two pixels lie on one surface, off the depth alone: for what is worked out at one and read at another
// (block_blur.cs; deferred_shading.fs, upsampled). Places are in view space.

// The step from `p` to the pixel beside it on one axis, along the surface `p` lies on: of the two sides (`on`, `back`: the
// pixel beside and the one past it; w under 0 where nothing was drawn) the one over which the surface runs on straight --
// over a plane 1/z goes evenly across the picture -- so a crease or an edge beside `p` does not bend its plane. (The side
// nearer in depth, as it was chosen by, is as often the one over the crease: where a wall meets a floor both are near.)
// 0 where nothing lies on either side.
vec3 sfeSurfaceStep(vec3 p, vec4 on1, vec4 on2, vec4 back1, vec4 back2) {
    // A picture's edge clamps a neighbour onto `p` itself: no neighbour.
    const bool on = on1.w > -0.5 && on1.xyz != p;
    const bool back = back1.w > -0.5 && back1.xyz != p;
    const float onBend = !on ? 1e30 : on2.w < -0.5 ? 1e20 : abs(1.0 / on2.z - 2.0 / on1.z + 1.0 / p.z);
    const float backBend = !back ? 1e30 : back2.w < -0.5 ? 1e20 : abs(1.0 / back2.z - 2.0 / back1.z + 1.0 / p.z);
    if (backBend < onBend) {
        return p - back1.xyz;
    }
    return on ? on1.xyz - p : vec3(0.0);
}

// The way the surface faces whose steps along the picture's two axes are `dx` and `dy`; towards the eye where they are
// degenerate -- by the angle between them, not their size: a millimetre a pixel near the eye made the cross product
// smaller than any fixed bound, and the ground there turned to face the eye in a hard line.
vec3 sfeSurfaceFacing(vec3 dx, vec3 dy) {
    const vec3 facing = cross(dx, dy);
    const float size2 = dot(facing, facing);
    return size2 > 1e-8 * dot(dx, dx) * dot(dy, dy) ? facing * inversesqrt(size2) : vec3(0.0, 0.0, 1.0);
}

// How far what lies `away` from a point is on the surface facing `facing` there, 1 to 0: by the angle it stands off the
// surface's plane at (kSfeOffSurface its sine), and by no more than `most` metres. `eye`: metres to the eye, for what the
// depth is rounded to. By metres alone everything within a few centimetres was the surface: by an eye a metre or two off
// that is a dozen pixels up any wall from the floor it stands on, and a lit wall's or a lit sole's edge lent the shadowed
// floor by it its light -- a bright line a pixel wide down the crease, brighter than the wall, as the floor faces the sun.
const float kSfeOffSurface = 0.35;
float sfeOnSurface(vec3 away, vec3 facing, float most, float eye) {
    const float off = dot(away, facing);
    const float rounding = 2e-4 * eye;
    return exp(-off * off / min(most * most, kSfeOffSurface * kSfeOffSurface * dot(away, away) + rounding * rounding));
}

// How far two pixels drawn with the normals `a` and `b` (unit) face one way, 1 to 0: whole within 26 degrees (a normal
// map's relief, a coarse mesh's smoothing go by less from a pixel to the next), none from 45. The depth alone does not
// tell a strip a pixel or two wide between two surfaces (a sheet's bevelled edge in a corner, a lip) from the one beside:
// nothing round it lies on its plane, and it took a wall's light it stood in the shadow of.
float sfeFacesAlike(vec3 a, vec3 b) {
    return smoothstep(0.7, 0.9, dot(a, b));
}
#endif
