#version 450 core
#extension GL_ARB_shader_viewport_layer_array : require
#include "sfe.glsl"
#include "sfe_impostor_steps.glsl"
#include "sfe_impostor.glsl"
#include "sfe_vertex_surface.glsl"
// A shape's impostor's frames (SceneImpostors' bake): a part's mesh drawn once a frame, an instance a frame, into the
// frame's layer of the bake's targets -- looked at from the frame's way round the shape (sfeImpostorDecode of its place on
// the grid), straight along it, over the sphere round the shape, its depth towards the frame's eye. At rest: no copy, no
// wind, no bones. Past the frames, the same from each way it is measured from (kSfeImpostorTests, sfeImpostorTestPlace),
// an instance and a layer each: the triangles' own pictures its frames are measured against (impostor_measure.cs).
layout(location = 0) in vec3 aPos;
layout(location = 1) in uvec2 aSurface; // VertexStreams::Surface
layout(location = 2) in vec2 aTexCoords;
layout(location = 7) in vec2 aTexCoords1;

// What each part's draw is pushed (SceneImpostors::BakePush): the sphere the frames picture, in the shape's space; whether
// they are over its upper half alone (kSfeImpostorHemi); the part's material's entry, and the part as the shape's voxels
// number it.
SFE_PUSH_BLOCK ImpostorBake {
    SfeImpostorBake bake;
};

layout(location = 0) out vec3 vPos;     // in the shape's space
layout(location = 1) out vec2 vUv;
layout(location = 2) out mat3 vTBN;     // in the shape's space
layout(location = 5) out vec2 vUv1;
layout(location = 6) out float vDepth;  // towards the frame's eye, a share of the sphere's radius, -1..1
layout(location = 7) flat out float vPiece;

void main() {
    uint frame = uint(SFE_INSTANCE_ID);
    uint frames = kSfeImpostorFrames * kSfeImpostorFrames;
    uint test = frame - frames;
    float u = frame < frames ? sfeImpostorFramePlace(frame % kSfeImpostorFrames) : sfeImpostorTestPlace(test % (kSfeImpostorFrames - 1u));
    float v = frame < frames ? sfeImpostorFramePlace(frame / kSfeImpostorFrames) : sfeImpostorTestPlace(test / (kSfeImpostorFrames - 1u));
    vec3 D;
    sfeImpostorDecode(u, v, (bake.flags & kSfeImpostorHemi) != 0u, D.x, D.y, D.z);
    vec3 R;
    vec3 U;
    sfeImpostorAxes(D.x, D.y, D.z, R.x, R.y, R.z, U.x, U.y, U.z);
    vec3 p = (aPos - bake.sphere.xyz) / bake.sphere.w;
    vDepth = dot(p, D);
    // Nearer the frame's eye nearer 0, by the depth test's Less.
    gl_Position = vec4(dot(p, R), dot(p, U), -vDepth, 1.0);
    gl_Layer = int(frame);

    vPos = aPos;
    vUv = aTexCoords;
    vUv1 = aTexCoords1;
    vec3 aNormal;
    vec3 aTangents;
    vec3 aBiTangents;
    sfeVertexSurface(aSurface, aNormal, aTangents, aBiTangents);
    vec3 N = normalize(aNormal);
    vec3 T = aTangents - N * dot(N, aTangents);
    if (dot(T, T) > 1e-8) {
        T = normalize(T);
        vec3 B = cross(N, T);
        if (dot(aBiTangents, B) < 0.0) {
            B = -B;
        }
        vTBN = mat3(T, B, N);
    }
    else {
        vTBN = mat3(vec3(0.0), vec3(0.0), N);
    }
    // Its triangle's piece of a dissolving surface, as a copy standing at the origin has it (sfe_gbuffer_vertex.glsl).
    vPiece = sfePieceKey(uint(SFE_MESH_VERTEX_ID), vec3(0.0));
}
