#pragma once

#include <cstdint>
#include <functional>
#include <vector>

namespace AssetsModule {
	// Where a heightfield's ground creases -- its slope turning along a line within a cell: a bank's top and foot, a
	// road's edge and its ditch's, a wall's top and foot -- its mesh's vertices nearest the line are put on it, and each
	// cell it crosses is split along the diagonal that follows it. On the grid alone a crease falls on the grid's rows and
	// columns, and one running slantwise over them is drawn in steps a cell long: a saw along a bank's top, a road's edge
	// in teeth. Found from the heights' own maker (`heightAt`, any point, the very heights at the samples), not from
	// what made the crease, so whatever makes one is drawn along it.
	//
	// The crease is looked for along each edge of the grid where the samples' slope turns by over half of Params
	// Heightfield "crease from": where along it the slope over half a cell before and after turns most, and that turn's
	// line found from the gradients either side of it (it runs square to how much they differ). A sample is moved onto the
	// nearest such line within kCreaseReach of a cell -- or where two meet, a corner, onto their meeting -- by as much of
	// the way as the turn's strength between "crease from" and "crease full" gives, its height the maker's there. The
	// samples put on one line, beside each other, are one crease (a corner's joins the two it stands between), and a
	// crease is kept only where its samples, all together, bring the cells round them nearer the maker's heights by
	// "crease gain" of how far off they were: else all are put back. So a crease is moved onto whole or not at all, never
	// in pieces (every other sample, or those by its ends: notches where the grid drew a straight edge); one along the
	// grid's rows, drawn straight by the grid, mostly stays, and two creases within a cell (a wall rising in one), which
	// cannot both have their samples, are drawn as the grid draws them. No cell is turned over: a sample whose move would fold one stays. Of the two diagonals a cell may be
	// split along, the one whose triangles stand nearer the maker's heights inside it.
	struct HeightfieldCreases {
		std::vector<float> shifts;      // 3 a sample, row by row as the heights: x, y (on the height), z; empty if none
		std::vector<uint8_t> diagonals; // a cell, (samples - 1) squared, row by row: 1 split from its first corner to the
		                                // one across (+x +z), 0 from its +x corner to its +z one (the grid's); empty if none
		size_t moved = 0;               // samples moved
	};
	using HeightAt = std::function<float(float x, float z)>;
	// Metres off its place on the grid, as a share of a cell, the most a sample is put onto a crease (a corner a little
	// further).
	inline constexpr float kCreaseReach = 0.45f;
	// `heights` samples x samples over `size` metres as HeightfieldComponent holds them, made by `heightAt` (called from
	// many threads at once).
	HeightfieldCreases heightfieldCreases(const std::vector<float>& heights, int samples, float size, const HeightAt& heightAt);
	// What heightfieldCreases goes by, its way and its numbers: other creases for the same heights when it changes. For
	// whatever keeps them, or what is built of them, by a key.
	uint64_t heightfieldCreasesVersion();
}
