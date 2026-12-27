#ifndef SFE_TILED_MAP_GLSL
#define SFE_TILED_MAP_GLSL
// A map held in tiles, one of each kind there is (Render::TiledMap): where in its texture a texel of the map lies. The
// texels one further along x, along y and along both lie beside it there, the map's edge again past its end.
const int kSfeTiledMapTile = 32; // TiledMap::kTile

// Its first texel: x the map's side in texels, y the tiles' first row, z how many tiles lie side by side.
vec4 sfeTiledMapOf(sampler2D map) {
    return texelFetch(map, ivec2(0), 0);
}

// The numbers of the tiles that hold the map's texel `at` (each of it in 0 to side - 1), a layer each.
vec4 sfeTiledMapTiles(sampler2D map, ivec2 at) {
    return texelFetch(map, at / kSfeTiledMapTile + ivec2(0, 1), 0);
}

// Where the map's texel `at` lies in the tile numbered `tile`.
ivec2 sfeTiledMapAt(vec4 of, float tile, ivec2 at) {
    int number = int(tile + 0.5);
    int across = int(of.z + 0.5);
    return ivec2(number % across, number / across) * (kSfeTiledMapTile + 1) + ivec2(0, int(of.y + 0.5)) + at % kSfeTiledMapTile;
}
#endif
