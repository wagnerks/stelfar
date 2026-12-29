#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// Small things scattered over a heightfield by rules -- grass, flowers, a forest floor's plants, reeds, lily pads -- and
// drawn by the engine (RenderPasses::ScatterPass) wherever they show: the application gives the models and the rules,
// the engine where and how far each is drawn, how fewer of them stand for the rest further off, their levels of detail,
// their shadows and the far ones on the line of the ground against the sky.
//
// What is scattered is declared here, before the renderer is made: layers, each a grid of cells over the field (a
// heightfield entity with a ScatterComponent) and the kinds of thing its cells grow, each kind its models. Where they
// grow and how is the application's, in its shader hooks (content's shaders/ of the same names stand in for the
// engine's):
//   sfe_user_scatter_map.glsl     vec4 sfeUserScatterMap(vec2 local): a map of the whole field, baked once and read
//                                 back, four numbers a point for the hooks below to read (sfeScatterMap) and for the
//                                 engine to know where a layer grows at all (Layer::grows).
//   sfe_user_scatter_grow.glsl    void sfeUserScatterGrow(inout SfeScatterCell cell): a cell's things, each put by
//                                 sfeScatterPut (where it is rooted, its scale, turn, shade, model, a word of the
//                                 application's), as often as the layer's perCell.
//   sfe_user_scatter_shown.glsl   bool sfeUserScatterShown(SfeScatterThing thing): whether a thing placed shows now.
//   sfe_user_scatter_pose.glsl    void sfeUserScatterPose(inout SfeScatterPose pose, SfeScatterThing thing): a thing's
//                                 pose this frame, as the engine made it (on the ground, turned, leant by the wind):
//                                 where it stands, how big, its colour, two vec4s of the application's own.
//   sfe_user_scatter_vertex.glsl  void sfeUserScatterVertex(SfeScatterPose pose, bool solid, vec2 foot, inout vec3
//                                 local, inout vec3 normal, inout vec2 away, inout vec3 colour): a vertex as the pose moves it, before the wind.
//   sfe_user_scatter_surface.glsl void sfeUserScatterSurface(vec3 world, bool solid, bool thin, inout vec3 colour): the
//                                 colour of its surface there.
// Each is handed the application's frame data (UserFrameSet, set 3). The engine's own of each grows nothing.
namespace SFE::Render::Scatter {
	// One kind of thing a layer grows: the models it is drawn by (the grow hook picks one, sfeScatterModel).
	struct Kind {
		// Model files (glTF): each of its meshes drawn with its material's colour (cut out by its alpha), and its relief
		// (Material::relief, its HEIGHT and NORMALS maps) on a single-sided one. A model whose material is double-sided is
		// cards -- blades, leaves, petals -- drawn coarser by its biggest cards far off (ScatterRules::cardLevel), lit from
		// the side seen and letting the light through; a single-sided one a solid surface (a moss cushion, a lily pad).
		std::vector<std::string> models;
		// Metres it is seen as, how far it is drawn going by: 0 its models' own, the mean of each one's height or half its
		// width where it lies flatter.
		float size = 0.f;
		// How far out it stands against its size: drawn to size * stands * the screen's pixels a metre a metre away over
		// Scatter/reachPixels (ScatterRules::metresAt); fewer of it stand for the rest from size over Scatter/fullPixels.
		float stands = 1.f;
		// The most times its own size each of the fewer is grown to make up for the rest (ScatterRules::thinned).
		float mostGrown = 2.f;
		// How far the wind leans it: a point h metres up by the gusts' lean (the trees' wind) times this times h squared.
		// 0: it stands still in the wind (a moss cushion, a lily pad), whether it is a surface or cards.
		float sway = 1.f;
		// The application's, handed to its hooks with each thing of the kind (SfeScatterThing::kindWord).
		uint32_t word = 0;
	};

	struct Layer {
		std::string name;
		std::vector<Kind> kinds;
		// Metres between the cells of its grid: a chunk of 16 metres is cut into as many as fit.
		float spacing = 0.5f;
		// The most things a cell grows.
		uint32_t perCell = 1;
		// The channels of the application's map (sfeUserScatterMap) it grows only where one of them is above 0, a bit each
		// (r 1, g 2, b 4, a 8): a chunk none of them reaches is never placed. 0: anywhere.
		uint32_t grows = 0;
		// Its things drawn on the line of the ground against the sky past their reach, as skyline() picks them. One layer.
		bool skyline = false;
		// Its things tile the ground (a lawn's turf, a carpet of moss): each of its models as wide as its cells are apart,
		// put one a cell at its middle (sfeScatterMiddle), the cells a whole number of a 16 metre chunk (so `spacing`
		// divides 16). So none of them thin: each is drawn whole out to its kind's reach, none dropped nor grown for
		// others (fewer standing for the rest would leave holes in it), and a thing's scale is its height alone, its
		// spread staying its cell's as it is put taller or shorter and as it fades, sinking into the ground. Its level
		// (cards, fewest) goes by its model's own height, whatever its scale, its blades as narrow however tall it is put;
		// and it has no phase of its own in the gusts' flutter, which would part one tile from the next.
		bool tiles = false;
	};

	// Before the renderer is made, main thread. False, logged, for one with no kinds, a name taken, or while a renderer
	// holds them.
	bool add(Layer layer);
	// Every layer, their measured sizes and the skyline's callbacks forgotten, unless a renderer holds them (false): an
	// application starting over with another set, a test.
	bool clear();
	// As added; and the layers' grids anew (setSpacing).
	std::vector<Layer> layers();
	// A layer's grid made `spacing` metres apart (its density tuned), every chunk of it placed anew. Any thread.
	void setSpacing(const std::string& layer, float spacing);
	// Everything placed anew and the map baked again: what the hooks read has changed (a number of the application's rule
	// tuned, or the data an application hands them as it takes a scene, which the pass may have taken first). Any thread.
	void placeAgain();
	// How many times either above was called: the pass places anew when it moves. Any thread.
	uint64_t changes();

	// The skyline's (Layer::skyline): the line of the ground against the sky round the eye is marched for, the ground's
	// and what stands over it, then the cells near it are asked what grows there. Both called on workers, with nothing of
	// the frame's: what they read must be the application's own copy.
	// What stands over the ground at world x, z, metres up (a wood's crowns): it hides what is behind it.
	using StandsOver = std::function<float(float x, float z)>;
	// A cell on the line: world x and z, its ground's height on the field (its own, not the entity's), the application's
	// map there (sfeUserScatterMap, 0..1), and the cell's indices on its lattice for a random number of its own.
	struct At {
		float x = 0.f;
		float z = 0.f;
		float ground = 0.f;
		std::array<float, 4> map{};
		int cellX = 0;
		int cellZ = 0;
	};
	// What grows there: a kind of the skyline layer (-1 nothing), its scale and its shade as the grow hook would give them.
	struct Grown {
		int kind = -1;
		float scale = 1.f;
		float shade = 1.f;
	};
	using SkylineGrows = std::function<Grown(const At&)>;
	// Any thread, before the renderer or after: the pass takes them as each march starts, so an application sets them
	// anew, with its copy, as it takes a scene. None: nothing over the ground, and nothing on the line.
	void skyline(StandsOver standsOver, SkylineGrows grows);
	StandsOver standsOver();
	SkylineGrows skylineGrows();

	// Where a kind is drawn on the screen the last frame had, metres from the eye: out to `reach`, shrinking away from
	// `fadeFrom`, fewer of it standing for the rest past `full`. 0s before its models are loaded. Any thread.
	struct Reach {
		float full = 0.f;
		float fadeFrom = 0.f;
		float reach = 0.f;
	};
	Reach reach(const std::string& layer, size_t kind);

	// The numbers it goes by, the Params group "Scatter": pixels tall on a screen 1080 lines high.
	struct Numbers {
		float reachPixels = 0.f;   // below which a thing is gone
		float fullPixels = 0.f;    // below which fewer stand for the rest
		float fadeFrom = 0.f;      // the share of its reach from which it shrinks away towards it
		float cardsPixels = 0.f;   // below which a model of cards is drawn by its biggest cards (cardShare of their area)
		float fewestPixels = 0.f;  // and by its fewest (fewestShare)
		float cardShare = 0.f;
		float fewestShare = 0.f;
		float cardWiden = 0.f;
		float shadowTexels = 0.f;  // a thing's height in a shadow map's texels below which it casts none there
		float shadowCardsTexels = 0.f;  // its height in a shadow map's texels below which it casts by its biggest cards
		float shadowFewestTexels = 0.f; // and by its fewest
		float shadowFullTexels = 0.f;   // below which fewer, widened, cast for the rest (0 none)
		float shadowSeen = 0.f;    // metres round the eye's view a shadow still counts in
		float reliefShadowTexels = 0.f;
		float placePerFrame = 0.f;
		bool zones = false;
		// The skyline's.
		bool farOn = false;
		float farReach = 0.f;
		float farSpacing = 0.f;
		float farGrow = 0.f;
		float farGrowMost = 0.f;
		float farBelow = 0.f;
		float farMove = 0.f;
	};
	Numbers numbers();
	void showZones(bool on);

	// The pass's: what reach() measures by. Its kinds' sizes as their models gave them (Kind::size 0), `sizes[layer][kind]`,
	// once they are loaded; the screen's pixels a metre a metre away each frame.
	void measured(std::vector<std::vector<float>> sizes);
	void screen(float pixelsPerMetre);
	// A renderer took the layers (true), add() and clear() refused while it holds them; or let them go, gone (false).
	void taken(bool holding);
}
