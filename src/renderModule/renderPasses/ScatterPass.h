#pragma once

#include <memory>
#include <vector>

#include "renderModule/renderPasses/RenderPass.h"

namespace SFE::Render::RenderPasses {
	// The scatter's things (Render::Scatter) drawn round the camera, into the G-buffer after the scene's opaque meshes and
	// into the sun's shadow cascades fine enough for them: grass, flowers, a forest floor's plants, reeds, lily pads, as an
	// application declares its layers of them and grows them in its hooks.
	//
	// The field they grow on is a heightfield with a ScatterComponent: the first in the world when the pass is made, and
	// each scene loaded after with one in place of the one before. Its map (sfeUserScatterMap) is baked once and read back:
	// a layer's chunks of 16 metres are placed only where its channels are. Each chunk in reach is placed on the GPU when
	// its turn comes (scatter_place.cs), into a slot of the pool as big as its band keeps -- a chunk far off only the
	// things the thinning can keep there -- and kept while it is near. Each frame the GPU sorts the things of the chunks in
	// view into lists by shape and level (scatter_cull.cs), the eye's and each cascade's, works out each one's pose
	// (scatter_pose.cs) and draws from them by indirect draws. Past their reach the things of the skyline layer are drawn on
	// the line of the ground against the sky, found on workers from the field's heights and the application's map.
	class ScatterPass : public RenderPass, public ShadowCasterPass {
	public:
		ScatterPass();
		// The line of the ground against the sky waited for if it is still being worked out.
		~ScatterPass() override;
		// The layers' models, the pipelines, then the field of the world as it is (takeScene).
		void init(SystemsModule::RenderData& renderDataHandle) override;
		// The props standing on the field, by their models' bounds.
		void gather(SystemsModule::RenderData& renderDataHandle) override;
		// The map read back once baked, the chunks in reach placed, held or let go, and the skyline's far ones.
		void prepare(SystemsModule::RenderData& renderDataHandle) override;
		void render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) override;

		// The things sorted on the GPU for the eye and for each cascade drawn this frame that is fine enough for them.
		void cullShadowCasters(const std::vector<Render::ShadowCascade>& cascades, Render::CommandListHandle cmd) override;
		// Into a depth-only render pass of a directional light's cascade: its own lists (cull).
		void drawShadowCasters(const Render::ShadowCascade& cascade) override;

	private:
		struct State;
		std::unique_ptr<State> mState;
	};
}
