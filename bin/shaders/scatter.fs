#version 450 core
#include "sfe.glsl"
#include "sfe_scatter.glsl"
#include "sfe_relief.glsl"
// A thing ScatterPass draws, into the G-buffer: its model's colour cut out by its alpha. A model of cards (blades,
// leaves, petals; its material double-sided) lit from whichever side the camera sees it with the normal leant towards
// the sky, and marked as letting light through for the lighting to show it against the sun. A solid one (a moss cushion,
// a lily pad) is a surface: lit by its own normal, letting nothing through, darker down to where it goes into the ground
// (the light its foot gets past the ground round it: kFootDark at the ground, all of it kFootReach metres up). Lit as a
// card, a mound was as bright on its sides as on its top and glowed against the sun: a flat lime blob.
// A solid one's relief (its material's, Material::relief): near the eye the tessellation moves the mesh by it
// (scatter_relief.tese); the rest of it, and all of it where the device has no tessellation, is the parallax here, the
// coordinates moved to where the eye's ray meets the heights; lit by its normal map (OpenGL's, green up) and shaded by
// its own heights towards the sun.
layout(location = 0) in vec3 vWorld;
layout(location = 1) in vec3 vNormal;
layout(location = 2) in vec2 vUv;
layout(location = 3) in vec4 vClip;
layout(location = 4) in vec4 vPrevClip;
layout(location = 5) flat in vec3 vColour;
layout(location = 6) flat in uint vShape;
layout(location = 7) in float vAbove;
layout(location = 8) in vec3 vLocal;
layout(location = 9) flat in vec4 vZone;

const float kFootDark = 0.5;
const float kFootReach = 0.12;

layout(location = 0) out vec4 gMaterial;
layout(location = 1) out vec4 gNormal;
layout(location = 2) out vec4 gAlbedoSpec;
layout(location = 3) out vec4 gVelocity;
layout(location = 4) out vec4 gEmissive;

layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SfeRenderMatrices matrices;
};
layout(SFE_SET(0, 9), std430) readonly buffer ScatterShapes {
    SfeScatterShape shapes[];
};
SFE_SCATTER_TEXTURES

SFE_SCATTER_DRAW

#include "sfe_user_scatter_surface.glsl"

void main() {
    if (sfeNearFaded(gl_FragCoord)) {
        discard;
    }
    SfeScatterShape shape = shapes[vShape];
    bool solid = shape.shape.z > 0.5;
    // First, while the quad's pixels are all here: a solid one's relief.
    vec2 uv = vUv;
    // Footprints of the output's pixels, not the render's, when TAA resolves up (sfe.glsl, detail.x).
    const float bias = matrices.detail.x;
    vec2 dx = dFdx(vUv) * exp2(bias);
    vec2 dy = dFdy(vUv) * exp2(bias);
    vec3 N = normalize(vNormal);
    float selfShade = -1.0;
    if (sfeScatterRelief(shape)) {
        uint heights = shape.textures.y;
        int channel = int(shape.textures.w);
        SfeReliefFrame frame = sfeReliefFrame(vLocal, vUv, vNormal);
        vec3 toEye = matrices.invView[3].xyz - vWorld;
        float distance = length(toEye);
        toEye /= max(distance, 1e-6);
        float carried = draw.params.z > 0.5 ? sfeReliefDisplaced(distance, shape.relief.w) : 0.0;
        float depth = shape.relief.x;
        SfeReliefHit hit;
        hit.uv = vUv;
        hit.along = 0.0;
        hit.height = sfeReliefAt(scatterTextures[heights], channel, vUv, dx, dy);
        if (carried < 1.0) {
            hit = sfeReliefParallax(scatterTextures[heights], channel, vUv, dx, dy, frame, toEye, depth * (1.0 - carried), shape.relief.y,
                shape.relief2.x);
        }
        uv = hit.uv;
        // The normal map's normal in the frame the coordinates run in: across by u, down the picture by v, its green up
        // the picture (OpenGL's), so against v.
        vec3 across = frame.gradU;
        vec3 down = frame.gradV;
        float most = max(length(across), length(down));
        if (shape.textures.z != kSfeScatterNone && most > 1e-8) {
            vec3 n = textureGrad(scatterTextures[shape.textures.z], uv, dx, dy).xyz * 2.0 - 1.0;
            N = normalize(across / most * n.x - down / most * n.y + N * max(n.z, 1e-3));
        }
        if (shape.relief2.y > 0.0 && matrices.sun.w > 0.5) {
            selfShade = shape.relief2.y * sfeReliefShadow(scatterTextures[heights], channel, hit, dx, dy, frame, matrices.sun.xyz, depth,
                shape.relief2.x);
        }
    }
    vec4 colour = solid ? textureGrad(scatterTextures[shape.textures.x], uv, dx, dy) : texture(scatterTextures[shape.textures.x], uv, bias);
    if (colour.a < 0.5) {
        discard;
    }
    float foot = 1.0;
    if (solid) {
        foot = mix(kFootDark, 1.0, smoothstep(0.0, kFootReach, vAbove));
    }
    else {
        N = sfeScatterSeenSide(N, matrices.invView[3].xyz - vWorld);
        N = normalize(mix(N, vec3(0.0, 1.0, 0.0), 0.35));
    }

    const float through = max(-shape.shape.z, 0.0);
    vec3 albedo = pow(colour.rgb, vec3(2.2)) * shape.tint.rgb * vColour * foot;
    sfeUserScatterSurface(vWorld, solid, through > 0.0, albedo);
    gMaterial = sfeGBufferMaterial(0.0, shape.relief2.w, through > 0.0 ? kSfeShadeThin : kSfeShadeLit, 0.0, sfeThrough(through, 0.0));
    gNormal = vec4(N, 0.0);
    gAlbedoSpec = vec4(mix(albedo, vZone.rgb * 0.6, 0.8 * vZone.w), shape.relief2.z);
    gVelocity = sfeGBufferVelocity(vClip, vPrevClip, 0.0, selfShade);
    gEmissive = vec4(0.0);
}
