#version 450 core
// The ground drawn dense near the camera (sfe_ground_patch.glsl), its vertices made by the tessellation between
// g_buffer_ground.vs and the terrain's fragment shader: each one on its triangle of the mesh, put together from the
// triangle's corners, then pressed in by the application's offset (sfeUserGroundOffset) as much as it takes there
// (sfeGroundPatchTake), read over as many metres as the pieces it is cut into (never less than the square's spacing),
// worked out from the vertex's own place alone so that the two triangles either side of an edge move it alike.
#include "sfe.glsl"

layout(triangles, fractional_odd_spacing, ccw) in;
invariant gl_Position;

layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SFE_SHARED_MATRICES
} matrices;

#include "sfe_lod.glsl"
#include "sfe_ground_patch.glsl"
// The application's offset: included here and in g_buffer_ground.vs alone.
#include "sfe_user_ground.glsl"

layout(location = 1) in vec2 tcTexCoords[];
layout(location = 2) in mat3 tcTBN[];
layout(location = 5) in vec2 tcTexCoords1[];
layout(location = 9) in vec3 tcGround[];
layout(location = 10) in vec2 tcGrid[];

// As g_buffer_ground.vs hands them to the terrain's shader.
layout(location = 0) out vec3 FragPos;
layout(location = 1) out vec2 TexCoords;
layout(location = 2) out mat3 TBN;
layout(location = 5) out vec2 TexCoords1;
layout(location = 6) flat out uint vMaterial;
layout(location = 7) out vec4 vClip;
layout(location = 8) out vec4 vPrevClip;
layout(location = 13) flat out uvec4 vWords;
layout(location = 16) flat out uvec4 vWordsMore;

void main() {
    precise vec3 b = gl_TessCoord;
    precise vec3 ground = tcGround[0] * b.x + tcGround[1] * b.y + tcGround[2] * b.z;
    precise vec2 xz = tcGrid[0] * b.x + tcGrid[1] * b.y + tcGrid[2] * b.z;
    TexCoords = tcTexCoords[0] * b.x + tcTexCoords[1] * b.y + tcTexCoords[2] * b.z;
    float height = tcTexCoords1[0].x * b.x + tcTexCoords1[1].x * b.y + tcTexCoords1[2].x * b.z;
    vec3 normal = tcTBN[0][2] * b.x + tcTBN[1][2] * b.y + tcTBN[2][2] * b.z;
    vec3 tangent = tcTBN[0][0] * b.x + tcTBN[1][0] * b.y + tcTBN[2][0] * b.z;

    float take = sfeGroundPatchTake(xz);
    float offset = 0.0;
    if (take > 0.0) {
        // The metres a piece spans here (g_buffer_ground.tesc's patchDeepest.y pixels at this distance), at the least the
        // square's spacing.
        float distance = length(ground - matrices.invView[3].xyz);
        float piece = matrices.patchDeepest.y * distance / max(sfeLodPixelsPerUnit(matrices.projection[1][1]), 1.0);
        offset = sfeUserGroundOffset(ground.xz, max(matrices.patchSquare.w, piece)) * take;
    }
    precise vec4 worldPos = vec4(ground + vec3(0.0, offset, 0.0), 1.0);
    FragPos = worldPos.xyz;
    // y: how much of the application's offset the shape here took, for a fragment shader that draws the rest itself.
    TexCoords1 = vec2(height, take);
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
