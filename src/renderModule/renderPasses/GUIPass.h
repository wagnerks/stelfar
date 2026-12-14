#pragma once
#include "ecss/Registry.h"
#include "renderModule/Held.h"
#include "renderModule/renderPasses/RenderPass.h"
#include "renderModule/TextRenderer.h"

namespace SFE::Render::RenderPasses {

	struct PosComponent {
		Math::Vec2 pos;
		Math::Vec2 size;


		Math::Vec2 pivot;
	};

	struct ColorComponent {
		Math::Vec4 color {1.f};
	};

	struct TextComponent {
		std::string text;
		float scale = 1.f;
	};

	struct FontComponent {
		Font* font = nullptr;
	};

	class GUIPass : public RenderPass {
	public:
		~GUIPass() override;
		void init(SystemsModule::RenderData& renderDataHandle) override;
		// The quads and the texts as the registry has them now, on the main thread, where the application writes it.
		void gather(SystemsModule::RenderData& renderDataHandle) override;
		// What gather took.
		void render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) override;

		static inline ecss::Registry<> registry;

		// What gather took for the frame: each quad's six corners in clip space and its colour; each text where it starts.
		struct Text {
			std::string text;
			Math::Vec2 at;
			float scale = 1.f;
			Math::Vec4 color{ 1.f };
			Font* font = nullptr;
		};
		std::vector<Math::Vec2> mVertices;
		std::vector<Math::Vec4> mColors;
		std::vector<Text> mTexts;


		// The shader modules its pipeline is made of, let go of with it.
		std::vector<Held<ShaderModuleHandle>> mShaders;
		Held<PipelineHandle> pipeline;

		Held<DescriptorSetLayoutHandle> mTexSetLayout;
		Held<DescriptorSetHandle> mTexSet;
		Held<RenderPassHandle> mRenderPass;

		Held<BufferHandle> drawDataUBO;
	};
}

