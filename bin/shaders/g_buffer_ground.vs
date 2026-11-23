#version 450 core
#include "sfe.glsl"
// The ground drawn dense near the camera (sfe_ground_patch.glsl), into the G-buffer with the terrain's own fragment
// shader and textures: what g_buffer.vs gives it for the terrain's mesh.
invariant gl_Position;
layout(location = 0) out vec3 FragPos;
layout(location = 1) out vec2 TexCoords;
layout(location = 2) out mat3 TBN;
layout(location = 5) out vec2 TexCoords1;
layout(location = 6) flat out uint vMaterial;
layout(location = 7) out vec4 vClip;
layout(location = 8) out vec4 vPrevClip;
// An entity's words as g_buffer.vs hands them on (sfe_words.glsl), for a fragment shader that reads them: the ground has
// none.
layout(location = 13) flat out uvec4 vWords;
layout(location = 16) flat out uvec4 vWordsMore;

layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SFE_SHARED_MATRICES
} matrices;

#include "sfe_ground_patch.glsl"
// The application's offset (sfeUserGroundOffset): included here alone, so no other shader compiles the application's
// file.
#include "sfe_user_ground.glsl"

// The terrain's heights, which its pass binds at 35 of set 0. The square is drawn by Utils::drawGroundPatch: a row of
// quads an instance, a column's vertices two to it, each quad four triangles round a vertex in its middle.
layout(SFE_SET(0, 35)) uniform sampler2D groundHeights;
// How far each of the mesh's vertices is moved, x, y and z (HeightfieldComponent::shifts), and w 1 where the cell it is
// the first corner of is split across (its diagonals), at 36: a texel of none where it has none.
layout(SFE_SET(0, 36)) uniform sampler2D groundShifts;

struct SfeGroundVertex {
    vec3 world;
    vec2 local;   // in the terrain's own space, as its mesh's texCoords
    float height; // its mesh's there, in its own space, as its texCoords1.x
    vec3 normal;  // its mesh's, as it is shaded between its vertices
    vec3 tangent;
    float take;   // sfeGroundPatchTake
};

float sfeGroundHeight(ivec2 at) {
    return texelFetch(groundHeights, clamp(at, ivec2(0), textureSize(groundHeights, 0) - 1), 0).r;
}

// The ground's slope at a sample along one axis from the heights a cell before and after it, as Terrain.cpp's
// vertexSlope: the mean of its two sides' where the ground bends, the steeper side's where it breaks (a wall, a kerb),
// over kBreakFrom to kBreakWhole of slope turned a metre across the sample.
float sfeGroundVertexSlope(float before, float here, float after, float spacing) {
    const float kBreakFrom = 2.0;
    const float kBreakWhole = 4.0;
    float down = (here - before) / spacing;
    float up = (after - here) / spacing;
    float steeper = abs(down) > abs(up) ? down : abs(up) > abs(down) ? up : 0.5 * (down + up);
    return mix(0.5 * (down + up), steeper, smoothstep(kBreakFrom, kBreakWhole, abs(up - down) / spacing));
}

// How far the mesh's vertex at `at` is moved, x, y and z; none past the shifts' edge (a texel of none: everywhere).
vec3 sfeGroundShift(ivec2 at) {
    ivec2 size = textureSize(groundShifts, 0);
    return size.x < 2 ? vec3(0.0) : texelFetch(groundShifts, clamp(at, ivec2(0), size - 1), 0).rgb;
}

// Whether the mesh's cell whose first corner is `at` is split across, from that corner to the one at +x +z.
bool sfeGroundAcross(ivec2 at) {
    ivec2 size = textureSize(groundShifts, 0);
    return size.x >= 2 && texelFetch(groundShifts, clamp(at, ivec2(0), size - 1), 0).a > 0.5;
}

// Where the mesh's vertex at `at` is drawn, in the terrain's own space less its corner: on the grid, moved by its shift.
vec3 sfeGroundPlace(ivec2 at, float spacing) {
    ivec2 held = clamp(at, ivec2(0), textureSize(groundHeights, 0) - 1);
    vec3 shift = sfeGroundShift(at);
    return vec3(float(held.x) * spacing, sfeGroundHeight(at), float(held.y) * spacing) + shift;
}

// A vertex of the terrain's mesh as Terrain.cpp makes it: its height (moved) and its shift sideways, its normal and
// tangent from its neighbours' -- by their heights, or where it or one of them is moved, square to where they are drawn.
void sfeGroundMeshVertex(ivec2 at, out float height, out vec2 shift, out vec3 normal, out vec3 tangent) {
    float spacing = matrices.patchGrid.z;
    vec3 moves = sfeGroundShift(at);
    height = sfeGroundHeight(at) + moves.y;
    shift = moves.xz;
    bool moved = false;
    for (int b = -1; b <= 1; ++b) {
        for (int a = -1; a <= 1; ++a) {
            moved = moved || any(notEqual(sfeGroundShift(at + ivec2(a, b)), vec3(0.0)));
        }
    }
    if (moved) {
        vec3 alongX = sfeGroundPlace(at + ivec2(1, 0), spacing) - sfeGroundPlace(at - ivec2(1, 0), spacing);
        vec3 alongZ = sfeGroundPlace(at + ivec2(0, 1), spacing) - sfeGroundPlace(at - ivec2(0, 1), spacing);
        normal = normalize(cross(alongZ, alongX));
        tangent = normalize(alongX);
        return;
    }
    float dx = sfeGroundVertexSlope(sfeGroundHeight(at - ivec2(1, 0)), height, sfeGroundHeight(at + ivec2(1, 0)), spacing);
    float dz = sfeGroundVertexSlope(sfeGroundHeight(at - ivec2(0, 1)), height, sfeGroundHeight(at + ivec2(0, 1)), spacing);
    normal = normalize(vec3(-dx, 1.0, -dz));
    tangent = normalize(vec3(1.0, dx, 0.0));
}

// Where the quads' middles' vertices begin (Utils::drawGroundPatch's kMiddles: twice its most columns, and 2).
const int kSfeGroundMiddles = 2 * 2048 + 2;

// The `vertex`th vertex of the `instance`th row: column vertex / 2 on the row's near side, or its far side if odd; from
// kSfeGroundMiddles, the middle of the quad in column vertex - kSfeGroundMiddles.
SfeGroundVertex sfeGroundPatchVertex(int vertex, int instance) {
    vec4 grid = matrices.patchGrid;
    vec4 square = matrices.patchSquare;
    vec2 at = vertex >= kSfeGroundMiddles ? vec2(float(vertex - kSfeGroundMiddles) + 0.5, float(instance) + 0.5)
        : vec2(float(vertex >> 1), float(instance + (vertex & 1)));
    int per = max(int(round(grid.z / square.w)), 1);
    ivec2 within = ivec2(floor(at / float(per)));
    ivec2 cell = ivec2(round((square.xy - grid.xy) / grid.z)) + within;
    vec2 into = (at - vec2(within * per)) / float(per);
    // The cell's corners: a, b along x, c along z, d across; split along b-c, or a-d where the mesh is (sfeGroundAcross).
    vec4 weights = into.x + into.y <= 1.0 ? vec4(1.0 - into.x - into.y, into.x, into.y, 0.0)
        : vec4(0.0, 1.0 - into.y, 1.0 - into.x, into.x + into.y - 1.0);
    if (sfeGroundAcross(cell)) {
        weights = into.x >= into.y ? vec4(1.0 - into.x, into.x - into.y, 0.0, into.y) : vec4(1.0 - into.y, 0.0, into.y - into.x, into.x);
    }
    float ha, hb, hc, hd;
    vec2 sa, sb, sc, sd;
    vec3 na, nb, nc, nd, ta, tb, tc, td;
    sfeGroundMeshVertex(cell, ha, sa, na, ta);
    sfeGroundMeshVertex(cell + ivec2(1, 0), hb, sb, nb, tb);
    sfeGroundMeshVertex(cell + ivec2(0, 1), hc, sc, nc, tc);
    sfeGroundMeshVertex(cell + ivec2(1, 1), hd, sd, nd, td);

    SfeGroundVertex v;
    v.height = dot(weights, vec4(ha, hb, hc, hd));
    v.normal = na * weights.x + nb * weights.y + nc * weights.z + nd * weights.w;
    v.tangent = ta * weights.x + tb * weights.y + tc * weights.z + td * weights.w;
    // Drawn where the mesh's triangle there is drawn, moved as its corners are; its local's that place (as the mesh's
    // texCoords). Eased out by its place on the grid, so the square's edge stays on the mesh's vertices.
    vec2 xz = grid.xy + (vec2(cell) + into) * grid.z;
    vec2 shift = sa * weights.x + sb * weights.y + sc * weights.z + sd * weights.w;
    vec2 drawn = xz + shift;
    v.local = drawn - grid.xy - 0.5 * grid.z * vec2(textureSize(groundHeights, 0) - 1);
    v.take = sfeGroundPatchTake(xz);
    float offset = 0.0;
    if (v.take > 0.0) {
        offset = sfeUserGroundOffset(drawn, square.w) * v.take;
    }
    v.world = vec3(drawn.x, grid.w + v.height + offset, drawn.y);
    return v;
}

void main() {
    SfeGroundVertex v = sfeGroundPatchVertex(SFE_VERTEX_ID, SFE_INSTANCE_ID);
    precise vec4 worldPos = vec4(v.world, 1.0);
    FragPos = v.world;
    TexCoords = v.local;
    // y: how much of the application's offset (sfeUserGroundOffset) the shape here took (sfeGroundPatchTake), for a
    // fragment shader that draws the rest of it itself.
    TexCoords1 = vec2(v.height, v.take);
    // The terrain's shader reads no material.
    vMaterial = 0u;
    vWords = uvec4(0u);
    vWordsMore = uvec4(0u);
    vec3 N = normalize(v.normal);
    vec3 T = normalize(v.tangent - N * dot(N, v.tangent));
    TBN = mat3(T, cross(N, T), N);
    // The ground stays where it is.
    vClip = matrices.PVNoJitter * worldPos;
    vPrevClip = matrices.prevPVNoJitter * worldPos;
    precise vec4 clipPos = matrices.PV * worldPos;
    gl_Position = clipPos;
    SFE_SCENE_CLIP(gl_Position);
}
