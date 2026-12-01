#version 450 core
// The ground drawn dense near the camera (sfe_ground_patch.glsl), between g_buffer_ground.vs and g_buffer_ground.tese:
// each of the mesh's triangles in the square cut where the application raises or lowers the ground about it
// (sfeUserGroundPressed), into as many pieces as it takes for the shape the application gives it to stray from them by
// no more than patchDeepest.z pixels on the screen (RenderSystem's "Ground"/"patchStrayPixels"), and never into pieces
// under patchDeepest.y pixels ("Ground"/"patchEdgePixels") nor finer than the square's spacing (TerrainPatch::square.w);
// pixels of a screen 1080 lines high whatever the frame's own (sfeLodPixelsPerUnit, the levels of detail's rule), so a
// 4K frame is cut as 1080p's is, not into four times the pieces for the same look;
// its edges on the square's own edge not at all, where they meet the mesh. Elsewhere it is drawn as it is: a piece costs
// the terrain's shader blocks of four pixels along each of its edges, whatever their share of them, and cut to a grid of
// 5 cm all over (as the ground drawn dense was) it took twice as long as the mesh over the same pixels; cut by size
// alone wherever pressed, a dirt road rutted all over took twice as long as its mesh (2.5 ms against 1.2), by how far
// its ruts stray from flat 1.8. By lengths as the screen shows them, not as the eye's distance makes them: an edge
// running away from the eye comes out short there. An edge's level is worked out from its own two ends alone, read from
// the same one, so the two triangles either side of it cut it alike and no crack opens.
#include "sfe.glsl"

layout(vertices = 3) out;

layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SFE_SHARED_MATRICES
} matrices;

#include "sfe_lod.glsl"
#include "sfe_ground_patch.glsl"
// Where the application raises or lowers the ground (sfeUserGroundPressed): included here and in g_buffer_ground.vs and
// .tese alone.
#include "sfe_user_ground.glsl"

layout(location = 0) in vec3 FragPos[];
layout(location = 1) in vec2 TexCoords[];
layout(location = 2) in mat3 TBN[];
layout(location = 5) in vec2 TexCoords1[];
layout(location = 9) in vec3 vGround[];
layout(location = 10) in vec2 vGrid[];

layout(location = 1) out vec2 tcTexCoords[];
layout(location = 2) out mat3 tcTBN[];
layout(location = 5) out vec2 tcTexCoords1[];
layout(location = 9) out vec3 tcGround[];
layout(location = 10) out vec2 tcGrid[];

// Whether the edge from grid places a to b lies along the square's edge.
bool sfeGroundOnRim(vec2 a, vec2 b) {
    vec4 square = matrices.patchSquare;
    float near = 0.01 * matrices.patchGrid.z;
    vec4 la = vec4(a - square.xy, square.xy + square.zz - a);
    vec4 lb = vec4(b - square.xy, square.xy + square.zz - b);
    return any(lessThan(max(abs(la), abs(lb)), vec4(near)));
}

// How many pieces the edge from a to b (on the mesh, at grid places ga and gb) is cut into by its size on the screen,
// wherever it is.
float sfeGroundEdgeLevel(vec3 a, vec3 b, vec2 ga, vec2 gb) {
    // Never finer than the square's spacing: as many pieces as it has vertices along the edge, held odd, so that the
    // pieces are even where the level reaches it (fractional_odd_spacing).
    float most = floor((length(ga - gb) / max(matrices.patchSquare.w, 1e-3) - 1.0) * 0.5 + 0.5) * 2.0 + 1.0;
    most = clamp(most, 1.0, 63.0);
    vec4 ca = matrices.PVNoJitter * vec4(a, 1.0);
    vec4 cb = matrices.PVNoJitter * vec4(b, 1.0);
    // An end at or behind the eye: as fine as it goes.
    if (min(ca.w, cb.w) < 0.05) {
        return most;
    }
    // Pixels of a screen 1080 lines high, as wide for its lines as the frame.
    float pixels = length((ca.xy / ca.w - cb.xy / cb.w) * vec2(matrices.screen.x / max(matrices.screen.y, 1.0), 1.0))
        * sfeLodPixelsPerUnit(1.0);
    return clamp(pixels / max(matrices.patchDeepest.y, 1.0), 1.0, most);
}

// The metres a pixel of a screen 1080 lines high spans at `distance` from the eye.
float sfeGroundPixelMetres(float distance) {
    return distance / max(sfeLodPixelsPerUnit(matrices.projection[1][1]), 1.0);
}

// How many pieces the edge from a to b (on the mesh, at grid places ga and gb) needs for the application's offset along
// it to stray from them by no more than patchDeepest.z pixels on the screen, at most `most`: read along it over as many
// metres as g_buffer_ground.tese reads it at the nearer end, at twice that apart, its bend (the offset's second
// differences) gives the length of a piece whose chord strays that far.
float sfeGroundEdgeStrayLevel(vec3 a, vec3 b, vec2 ga, vec2 gb, float most) {
    if (most <= 1.0) {
        return 1.0;
    }
    // Both triangles either side of the edge read it from the same end.
    if (ga.x > gb.x || (ga.x == gb.x && ga.y > gb.y)) {
        vec3 t = a; a = b; b = t;
    }
    vec3 eye = matrices.invView[3].xyz;
    float distance = min(length(a - eye), length(b - eye));
    float pixel = sfeGroundPixelMetres(distance);
    float footprint = max(matrices.patchSquare.w, matrices.patchDeepest.y * pixel);
    float len = length(b.xz - a.xz);
    int samples = int(clamp(ceil(len / (2.0 * footprint)), 2.0, 16.0));
    float before = sfeUserGroundOffset(a.xz, footprint);
    float here = sfeUserGroundOffset(mix(a.xz, b.xz, 1.0 / float(samples)), footprint);
    float bend = 0.0;
    for (int k = 2; k <= samples; ++k) {
        float next = sfeUserGroundOffset(mix(a.xz, b.xz, float(k) / float(samples)), footprint);
        bend = max(bend, abs(before - 2.0 * here + next));
        before = here;
        here = next;
    }
    // A chord over n of the samples strays by about n * n * bend / 8.
    float stray = max(matrices.patchDeepest.z, 0.01) * pixel;
    return clamp(float(samples) * sqrt(bend / (8.0 * stray)), 1.0, most);
}

void main() {
    tcTexCoords[gl_InvocationID] = TexCoords[gl_InvocationID];
    tcTBN[gl_InvocationID] = TBN[gl_InvocationID];
    tcTexCoords1[gl_InvocationID] = TexCoords1[gl_InvocationID];
    tcGround[gl_InvocationID] = vGround[gl_InvocationID];
    tcGrid[gl_InvocationID] = vGrid[gl_InvocationID];
    gl_out[gl_InvocationID].gl_Position = gl_in[gl_InvocationID].gl_Position;

    if (gl_InvocationID == 0) {
        // Outer edge k lies opposite control point k: cut where it is pressed about it and off the square's edge, by how
        // far the shape strays from it. The inside as finely as its finest edge, or, where its middle is pressed (a print
        // inside a cell), as far as its middle strays from its corners asks.
        float l0 = sfeGroundEdgeLevel(vGround[1], vGround[2], vGrid[1], vGrid[2]);
        float l1 = sfeGroundEdgeLevel(vGround[2], vGround[0], vGrid[2], vGrid[0]);
        float l2 = sfeGroundEdgeLevel(vGround[0], vGround[1], vGrid[0], vGrid[1]);
        float o0 = !sfeGroundOnRim(vGrid[1], vGrid[2]) && sfeUserGroundPressed(vGround[1].xz, vGround[2].xz)
            ? sfeGroundEdgeStrayLevel(vGround[1], vGround[2], vGrid[1], vGrid[2], l0) : 1.0;
        float o1 = !sfeGroundOnRim(vGrid[2], vGrid[0]) && sfeUserGroundPressed(vGround[2].xz, vGround[0].xz)
            ? sfeGroundEdgeStrayLevel(vGround[2], vGround[0], vGrid[2], vGrid[0], l1) : 1.0;
        float o2 = !sfeGroundOnRim(vGrid[0], vGrid[1]) && sfeUserGroundPressed(vGround[0].xz, vGround[1].xz)
            ? sfeGroundEdgeStrayLevel(vGround[0], vGround[1], vGrid[0], vGrid[1], l2) : 1.0;
        vec3 middle = (vGround[0] + vGround[1] + vGround[2]) / 3.0;
        float inner = max(o0, max(o1, o2));
        if (sfeUserGroundPressed(middle.xz, middle.xz)) {
            // Its middle against its corners: a chord over the whole triangle strays by about that.
            vec3 eye = matrices.invView[3].xyz;
            float pixel = sfeGroundPixelMetres(length(middle - eye));
            float footprint = max(matrices.patchSquare.w, matrices.patchDeepest.y * pixel);
            float corners = (sfeUserGroundOffset(vGround[0].xz, footprint) + sfeUserGroundOffset(vGround[1].xz, footprint)
                + sfeUserGroundOffset(vGround[2].xz, footprint)) / 3.0;
            float off = abs(sfeUserGroundOffset(middle.xz, footprint) - corners);
            inner = max(inner, clamp(sqrt(off / (max(matrices.patchDeepest.z, 0.01) * pixel)), 1.0, max(l0, max(l1, l2))));
        }
        gl_TessLevelOuter[0] = o0;
        gl_TessLevelOuter[1] = o1;
        gl_TessLevelOuter[2] = o2;
        gl_TessLevelInner[0] = inner;
    }
}
