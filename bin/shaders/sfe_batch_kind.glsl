#ifndef SFE_BATCH_KIND_GLSL
#define SFE_BATCH_KIND_GLSL
// What a batch of the scene's lists is, its record's last word: renderModule/BatchKind.h's, which says what each means.
const uint kSfeBatchPlain = 0u;
const uint kSfeBatchTreeBin = 1u;
const uint kSfeBatchClustered = 2u;
const uint kSfeBatchClusterDraw = 3u;
const uint kSfeBatchGround = 4u;
#endif
