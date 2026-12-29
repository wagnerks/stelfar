#ifndef SFE_WORDS_GLSL
#define SFE_WORDS_GLSL
// An entity's words (EntityUser.h): eight u32 an application keeps for each entity, word 7 the kind of whoever wrote
// them (0: nobody). g_buffer.vs reads them by the entity's id from binding 37 of set 0 and hands them on flat; a
// fragment shader drawn after it reads them here. A vertex shader that stands in for g_buffer.vs writes the same two
// outputs at the same locations under the same names (0s for an entity without words).
#if defined(SFE_WORDS_SET)
// A shader that finds the words itself sets them before anything reads them (voxel.fs: those of the copy a voxel is of).
uvec4 vWords = uvec4(0u);
uvec4 vWordsMore = uvec4(0u);
#elif defined(SFE_NO_WORDS)
// The variant drawn for the entities none reach (GpuScene::fragmentVariant: no words of their own, and the engine's
// vertex shader, which hands on no others; and the far copies with none, SceneCopies::kWithoutWords): 0s, so the compiler leaves out whatever reads them, as it has to -- kept,
// an application's code for the kinds it writes holds its registers for every surface even where none is of them (the
// game's surface hook, the solid surface's 96 of them for 80 and 305 KB of code for 28).
const uvec4 vWords = uvec4(0u);
const uvec4 vWordsMore = uvec4(0u);
#else
layout(location = 13) flat in uvec4 vWords;     // words 0-3
layout(location = 16) flat in uvec4 vWordsMore; // words 4-7
#endif

// The kind of whoever wrote this entity's words, 0 for none. In the variant drawn for the entities of one kind
// (SFE_WORDS_KIND, GpuScene::fragmentVariant) that kind or none, so the compiler leaves out the application's code for all
// the others.
uint sfeWordsKind() {
#ifdef SFE_WORDS_KIND
    return vWordsMore.w == uint(SFE_WORDS_KIND) ? uint(SFE_WORDS_KIND) : 0u;
#else
    return vWordsMore.w;
#endif
}
#endif
