#version 450 core
#include "sfe.glsl"
// The ground drawn dense near the camera (sfe_ground_patch.glsl), into the G-buffer with the terrain's own fragment
// shader and textures: what g_buffer.vs gives it for the terrain's mesh. A corner of one of the mesh's triangles in the
// square a vertex, three a patch, which g_buffer_ground.tesc cuts by its size on the screen and g_buffer_ground.tese
// presses in; drawn without them (no tessellation), the mesh's triangles pressed in at their corners.
invariant gl_Position;
layout(location = 0) out vec3 FragPos;
layout(location = 1) out vec2 TexCoords;
layout(location = 2) out mat3 TBN;
layout(location = 5) out vec2 TexCoords1;
layout(location = 6) flat out uint vMaterial;
layout(location = 7) out vec4 vClip;
layout(location = 8) out vec4 vPrevClip;
// For the tessellation: where the corner is on the mesh, not pressed in, and its place on the grid, before the mesh's
// shifts (sfeGroundPatchTake's).
layout(location = 9) out vec3 vGround;
layout(location = 10) out vec2 vGrid;
// An entity's words as g_buffer.vs hands them on (sfe_words.glsl), for a fragment shader that reads them: the ground has
// none.
layout(location = 13) flat out uvec4 vWords;
layout(location = 16) flat out uvec4 vWordsMore;

layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SfeRenderMatrices matrices;
};

#include "sfe_ground_patch.glsl"
// The application's offset (sfeUserGroundOffset): included here and in g_buffer_ground.tese alone, so no other shader
// compiles the application's file.
#include "sfe_user_ground.glsl"

// The terrain's heights, which its pass binds at 35 of set 0. The square is drawn by Utils::drawGroundPatch: two of the
// mesh's triangles a cell of the square, row by row.
layout(SFE_SET(0, 35)) uniform sampler2D groundHeights;
// How far each of the mesh's vertices is moved, x, y and z (HeightfieldComponent::shifts), and w 1 where the cell it is
// the first corner of is split across (its diagonals) and 2 more where that cell is not drawn, a model of its own giving
// its ground finer (HeightfieldFine), at 36, in tiles: a texel of none where it has none.
#include "sfe_tiled_map.glsl"
layout(SFE_SET(0, 36)) uniform sampler2D groundShifts;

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

// The shifts' texel of the mesh's vertex at `at`, its edge's past it; none of a texture of one texel, which moves nothing.
vec4 sfeGroundShiftTexel(ivec2 at) {
    if (textureSize(groundShifts, 0).x < 2) {
        return vec4(0.0);
    }
    vec4 of = sfeTiledMapOf(groundShifts);
    ivec2 held = clamp(at, ivec2(0), ivec2(int(of.x) - 1));
    return texelFetch(groundShifts, sfeTiledMapAt(of, sfeTiledMapTiles(groundShifts, held).x, held), 0);
}

// How far the mesh's vertex at `at` is moved, x, y and z.
vec3 sfeGroundShift(ivec2 at) {
    return sfeGroundShiftTexel(at).rgb;
}

// What the mesh's cell whose first corner is `at` is: 1 split across, from that corner to the one at +x +z, 2 not drawn.
int sfeGroundCell(ivec2 at) {
    return int(sfeGroundShiftTexel(at).a + 0.5);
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

// The corners of a cell's two triangles, as the mesh splits it (sfeGroundCell): a, b along x, c along z, d across;
// along b-c (a c b, b c d), or along a-d (a d b, a c d). Wound as the terrain's own cells are.
const ivec2 kSfeGroundCorners[12] = ivec2[](
    ivec2(0, 0), ivec2(0, 1), ivec2(1, 0), ivec2(1, 0), ivec2(0, 1), ivec2(1, 1),
    ivec2(0, 0), ivec2(1, 1), ivec2(1, 0), ivec2(0, 0), ivec2(0, 1), ivec2(1, 1));

void main() {
    vec4 grid = matrices.patchGrid;
    vec4 square = matrices.patchSquare;
    int cells = max(int(round(square.z / grid.z)), 1);
    int vertex = SFE_VERTEX_ID;
    int cellIndex = vertex / 6;
    ivec2 cell = ivec2(round((square.xy - grid.xy) / grid.z)) + ivec2(cellIndex % cells, cellIndex / cells);
    int its = sfeGroundCell(cell);
    // A cell not drawn: its triangles all at its first corner, covering nothing.
    ivec2 at = its >= 2 ? cell : cell + kSfeGroundCorners[(its == 1 ? 6 : 0) + vertex % 6];

    float height;
    vec2 shift;
    vec3 normal;
    vec3 tangent;
    sfeGroundMeshVertex(at, height, shift, normal, tangent);
    vec2 xz = grid.xy + vec2(at) * grid.z;
    vec2 drawn = xz + shift;
    float take = sfeGroundPatchTake(xz);
    vGround = vec3(drawn.x, grid.w + height, drawn.y);
    vGrid = xz;
    float offset = take > 0.0 ? sfeUserGroundOffset(drawn, square.w) * take : 0.0;
    precise vec4 worldPos = vec4(vGround + vec3(0.0, offset, 0.0), 1.0);
    FragPos = worldPos.xyz;
    TexCoords = drawn - grid.xy - 0.5 * grid.z * vec2(textureSize(groundHeights, 0) - 1);
    // y: how much of the application's offset (sfeUserGroundOffset) the shape here took (sfeGroundPatchTake), for a
    // fragment shader that draws the rest of it itself.
    TexCoords1 = vec2(height, take);
    // The terrain's shader reads no material.
    vMaterial = 0u;
    vWords = uvec4(0u);
    vWordsMore = uvec4(0u);
    vec3 N = normalize(normal);
    vec3 T = normalize(tangent - N * dot(N, tangent));
    TBN = mat3(T, cross(N, T), N);
    // The ground stays where it is.
    vClip = matrices.PVNoJitter * worldPos;
    vPrevClip = matrices.prevPVNoJitter * worldPos;
    precise vec4 clipPos = matrices.PV * worldPos;
    gl_Position = clipPos;
    SFE_SCENE_CLIP(gl_Position);
}
