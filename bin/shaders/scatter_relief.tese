#version 450 core
// A solid shape's vertices made by the tessellation after scatter_relief.tesc: put together from its patch's three as
// scatter.vs left them, then moved along its normal by its heights, (h - mid) * depth, all of it near the eye and none
// past the distance it is displaced to (sfeReliefDisplaced), where the parallax in scatter.fs takes it over; into the
// G-buffer's view, or a light's as scatter.vs puts a thing there. The heights at the level whose texels are about the
// pieces' size (sfeReliefMeshLod), in a shadow map the pieces it is cut into there.
#include "sfe.glsl"
#include "sfe_scatter.glsl"
#define SFE_RELIEF_NO_DERIVATIVES
#include "sfe_relief.glsl"

layout(triangles, fractional_odd_spacing, ccw) in;

layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SFE_SHARED_MATRICES
} matrices;
layout(SFE_SET(0, 9), std430) readonly buffer ScatterShapes {
    SfeScatterShape shapes[];
};
SFE_SCATTER_TEXTURES

SFE_SCATTER_DRAW

layout(location = 0) in vec3 tcWorld[];
layout(location = 1) in vec3 tcNormal[];
layout(location = 2) in vec2 tcUv[];
layout(location = 3) in vec4 tcClip[];
layout(location = 4) in vec4 tcPrevClip[];
layout(location = 5) in vec3 tcColour[];
layout(location = 6) in uint tcShape[];
layout(location = 7) in float tcAbove[];
layout(location = 8) in vec3 tcLocal[];
layout(location = 9) in vec4 tcZone[];

// As scatter.vs hands them on.
layout(location = 0) out vec3 vWorld;
layout(location = 1) out vec3 vNormal;
layout(location = 2) out vec2 vUv;
layout(location = 3) out vec4 vClip;
layout(location = 4) out vec4 vPrevClip;
layout(location = 5) flat out vec3 vColour;
layout(location = 6) flat out uint vShape;
layout(location = 7) out float vAbove;
layout(location = 8) out vec3 vLocal;
layout(location = 9) flat out vec4 vZone;

void main() {
    vec3 b = gl_TessCoord;
    vec3 world = tcWorld[0] * b.x + tcWorld[1] * b.y + tcWorld[2] * b.z;
    vec3 normal = tcNormal[0] * b.x + tcNormal[1] * b.y + tcNormal[2] * b.z;
    vUv = tcUv[0] * b.x + tcUv[1] * b.y + tcUv[2] * b.z;
    vec4 clip = tcClip[0] * b.x + tcClip[1] * b.y + tcClip[2] * b.z;
    vec4 prevClip = tcPrevClip[0] * b.x + tcPrevClip[1] * b.y + tcPrevClip[2] * b.z;
    float above = tcAbove[0] * b.x + tcAbove[1] * b.y + tcAbove[2] * b.z;
    vec3 local = tcLocal[0] * b.x + tcLocal[1] * b.y + tcLocal[2] * b.z;
    vColour = tcColour[0];
    vShape = tcShape[0];
    vZone = tcZone[0];

    SfeScatterShape shape = shapes[tcShape[0]];
    vec3 offset = vec3(0.0);
    float normalLength = length(normal);
    if (sfeScatterRelief(shape) && normalLength > 1e-6) {
        float distance = length(world - matrices.invView[3].xyz);
        float carried = sfeReliefDisplaced(distance, shape.relief.w);
        if (carried > 0.0) {
            float piece = sfeReliefPieceMetres(shape.relief.z, distance, matrices.projection[1][1]);
            if (draw.params.y > 0.0) {
                piece = max(piece, 1.0 / draw.params.y);
            }
            uint heights = shape.textures.y;
            float lod = sfeReliefMeshLod(tcWorld[0], tcWorld[1], tcWorld[2], tcUv[0], tcUv[1], tcUv[2], b,
                vec2(textureSize(scatterTextures[heights], 0)), piece);
            float height = textureLod(scatterTextures[heights], vUv, lod)[int(shape.textures.w)];
            offset = (normal / normalLength) * ((height - shape.relief.y) * shape.relief.x * carried);
        }
    }
    world += offset;
    vWorld = world;
    vNormal = normal;
    vLocal = local + offset;
    vAbove = above + offset.y;
    if (draw.params.x > 0.5) {
        vClip = vec4(0.0);
        vPrevClip = vec4(0.0);
        gl_Position = draw.viewProj * vec4(world, 1.0);
        gl_Position.z = max(gl_Position.z, -gl_Position.w); // pancaked; see cascadeShadowMap_csm.vs
        return;
    }
    vClip = clip + matrices.PVNoJitter * vec4(offset, 0.0);
    vPrevClip = prevClip + matrices.prevPVNoJitter * vec4(offset, 0.0);
    gl_Position = matrices.PV * vec4(world, 1.0);
    SFE_SCENE_CLIP(gl_Position);
}
