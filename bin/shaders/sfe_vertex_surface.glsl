#ifndef SFE_VERTEX_SURFACE_GLSL
#define SFE_VERTEX_SURFACE_GLSL
// How a vertex is turned, opened from its two words (VertexStreams::Surface): its normal, its tangent and its bitangent
// at unit length, each nought where the mesh has none.
vec3 sfeUnfolded(int x, int y, float mostY) {
    if (x == -32768) {
        return vec3(0.0);
    }
    vec2 p = vec2(float(x) / 32767.0, float(y) / mostY);
    vec3 n = vec3(p, 1.0 - abs(p.x) - abs(p.y));
    float under = max(-n.z, 0.0);
    n.xy += vec2(n.x >= 0.0 ? -under : under, n.y >= 0.0 ? -under : under);
    return normalize(n);
}

void sfeVertexSurface(uvec2 words, out vec3 normal, out vec3 tangent, out vec3 biTangent) {
    ivec2 w = ivec2(words);
    normal = sfeUnfolded((w.x << 16) >> 16, w.x >> 16, 32767.0);
    tangent = sfeUnfolded((w.y << 16) >> 16, (w.y << 1) >> 17, 16383.0);
    biTangent = cross(normal, tangent) * (w.y < 0 ? -1.0 : 1.0);
}
#endif
