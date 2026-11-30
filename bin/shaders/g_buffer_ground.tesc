#version 450 core
// The ground drawn dense near the camera (sfe_ground_patch.glsl), between g_buffer_ground.vs and g_buffer_ground.tese:
// each of the mesh's triangles in the square cut where the application raises or lowers the ground about it
// (sfeUserGroundPressed), so that its pieces come out about patchDeepest.y pixels on the screen (RenderSystem's
// "Ground"/"patchEdgePixels"), never finer than the square's spacing (TerrainPatch::square.w), and its edges on the
// square's own edge not at all, where they meet the mesh. Elsewhere it is drawn as it is: a piece costs the terrain's
// shader blocks of four pixels along each of its edges, whatever their share of them, and cut to a grid of 5 cm all over
// (as the ground drawn dense was) it took twice as long as the mesh over the same pixels. By its length as the screen
// shows it, not as the eye's distance makes it: an edge running away from the eye comes out short there. An edge's level
// is worked out from its own two ends alone, so the two triangles either side of it cut it alike and no crack opens.
#include "sfe.glsl"

layout(vertices = 3) out;

layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SFE_SHARED_MATRICES
} matrices;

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
    float pixels = length((ca.xy / ca.w - cb.xy / cb.w) * 0.5 * matrices.screen.xy);
    return clamp(pixels / max(matrices.patchDeepest.y, 1.0), 1.0, most);
}

void main() {
    tcTexCoords[gl_InvocationID] = TexCoords[gl_InvocationID];
    tcTBN[gl_InvocationID] = TBN[gl_InvocationID];
    tcTexCoords1[gl_InvocationID] = TexCoords1[gl_InvocationID];
    tcGround[gl_InvocationID] = vGround[gl_InvocationID];
    tcGrid[gl_InvocationID] = vGrid[gl_InvocationID];
    gl_out[gl_InvocationID].gl_Position = gl_in[gl_InvocationID].gl_Position;

    if (gl_InvocationID == 0) {
        // Outer edge k lies opposite control point k: cut where it is pressed about it and off the square's edge. The
        // inside as finely as its finest edge, or, pressed about its middle alone (a print inside a cell), as its edges
        // would be cut.
        float l0 = sfeGroundEdgeLevel(vGround[1], vGround[2], vGrid[1], vGrid[2]);
        float l1 = sfeGroundEdgeLevel(vGround[2], vGround[0], vGrid[2], vGrid[0]);
        float l2 = sfeGroundEdgeLevel(vGround[0], vGround[1], vGrid[0], vGrid[1]);
        float o0 = !sfeGroundOnRim(vGrid[1], vGrid[2]) && sfeUserGroundPressed(vGround[1].xz, vGround[2].xz) ? l0 : 1.0;
        float o1 = !sfeGroundOnRim(vGrid[2], vGrid[0]) && sfeUserGroundPressed(vGround[2].xz, vGround[0].xz) ? l1 : 1.0;
        float o2 = !sfeGroundOnRim(vGrid[0], vGrid[1]) && sfeUserGroundPressed(vGround[0].xz, vGround[1].xz) ? l2 : 1.0;
        vec2 middle = (vGround[0].xz + vGround[1].xz + vGround[2].xz) / 3.0;
        float inner = max(o0, max(o1, o2));
        if (inner <= 1.0 && sfeUserGroundPressed(middle, middle)) {
            inner = max(l0, max(l1, l2));
        }
        gl_TessLevelOuter[0] = o0;
        gl_TessLevelOuter[1] = o1;
        gl_TessLevelOuter[2] = o2;
        gl_TessLevelInner[0] = inner;
    }
}
