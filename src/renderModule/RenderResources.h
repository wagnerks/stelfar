#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "renderModule/Held.h"
#include "renderModule/WhileUsed.h"
#include "rhi/RenderHardwareInterface.h"

namespace SFE::Render {
	// What a screen target is: its format, the picture's size over `divisor`, and how it is used. The picture's size is the
	// render's (ViewportData::renderW, renderH), or with `post` the resolved picture's (postW, postH): a target of the temporal
	// resolve's or of a pass after it.
	struct TargetDesc {
		TextureFormat format = TextureFormat::RGBA16F;
		int divisor = 1;
		TextureUsage usage = TextureUsage::ColorAttachment | TextureUsage::Sampled;
		bool post = false;
	};

	// The screen targets the passes hold, by name, and the framebuffers built over the frame's targets: a name is one
	// texture, shared by every pass that asks for it and freed with its last holder (Held). A pass names its own after its
	// entry, `<RenderPass::name>.<what>`, so they are its entry's alone, however many entries its class has.
	//
	// The scene's picture itself (FrameId::Final) is no pass's: the lighting draws it, and a pass that draws it anew from
	// the one before, or wants a copy of it to read while it draws into it, takes the next (nextPicture). There are two of
	// them, handed back and forth, however many passes do so: each a target of its pass's own was read once in the frame and
	// held all of it.
	// RenderSystem keeps it; passes reach it through RenderData::resources. Main thread.
	class Resources {
	public:
		// The target of that name at the picture's size now: made on the first ask, the same object on every other while
		// anyone holds it, made again in its place when asked at another size (a pass's resize) -- every holder then holds
		// the new one, and makes again only what it built over it. Asked as another than it is held as (format, divisor,
		// usage), refused and said: none.
		Held<TextureHandle> target(const std::string& name, const TargetDesc& desc);

		// A framebuffer over `color` with `depth` for `renderPass`, `color`'s size where it is one of these targets (the
		// render's otherwise): one for each three of them, kept
		// until the frame's targets change (targetsChanged). What FinalDepthTargets gives the passes drawing into the lit
		// picture, kept here so that none of them outlives a target let go of, whether or not its pass draws again.
		// Without a `depth`, over the colour alone.
		FramebufferHandle framebuffer(TextureHandle color, TextureHandle depth, RenderPassHandle renderPass);

		// A picture of the scene, RGBA16F, and a framebuffer over it.
		struct Picture {
			TextureHandle texture{};
			FramebufferHandle framebuffer{};
		};
		// The one of the two pictures that `now` is not, for `renderPass` (none: to be blitted into): to draw the scene's
		// picture into anew from `now`, or to copy it into. What it held is lost, so only what is over by then may be in it: it is
		// good till the next call after the frame's picture is another. The render's size, or with `post` the resolved picture's
		// (TargetDesc::post) -- the same two where that is the same.
		Picture nextPicture(TextureHandle now, RenderPassHandle renderPass, bool post = false);
		// The set of the frame's targets has changed -- the picture drawn at a new size, a pass made or let go (RenderSystem,
		// as it counts RenderData::targetsVersion up): every framebuffer kept over them is let go of, at once.
		void targetsChanged();

		// The targets held now, by name, and what each one is.
		struct HeldTarget {
			std::string name;
			long holders = 0;
			uint64_t bytes = 0;
		};
		std::vector<HeldTarget> held() const;
		// What the target of that name takes on the device, 0 when none holds it; and how many hold it.
		uint64_t bytes(std::string_view name) const;
		long holders(std::string_view name) const;

	private:
		struct Target {
			std::weak_ptr<TextureHandle> slot;
			TargetDesc desc;
			uint32_t width = 0;
			uint32_t height = 0;
		};
		const Target* live(std::string_view name) const;
		std::map<std::string, Target, std::less<>> mTargets;
		struct Framebuffer {
			TextureHandle color;
			TextureHandle depth;
			RenderPassHandle renderPass;
			// The target the colour is, where it is one of these: gone, or made again, the framebuffer goes too.
			bool named = false;
			std::weak_ptr<TextureHandle> of;
			Held<FramebufferHandle> fbo;
		};
		std::vector<Framebuffer> mFramebuffers;
		// The scene's pictures: two of the render's size, two of the resolved one's where that is another.
		static constexpr std::array<const char*, 4> kPictures = { "picture.0", "picture.1", "picture.post.0", "picture.post.1" };
		std::array<WhileUsed<Held<TextureHandle>>, 4> mPictures{ WhileUsed<Held<TextureHandle>>(kPictures[0]),
			WhileUsed<Held<TextureHandle>>(kPictures[1]), WhileUsed<Held<TextureHandle>>(kPictures[2]),
			WhileUsed<Held<TextureHandle>>(kPictures[3]) };
	};

	// A target and a framebuffer over it: what a pass keeps while it draws into it (WhileUsed).
	struct ScreenTarget {
		Held<TextureHandle> texture;
		Held<FramebufferHandle> framebuffer;
	};

	// A screen pass's target from `resources` under `name` and a framebuffer over it for `renderPass` (none for a copy's
	// target, which is blitted into): what Utils::screenTarget makes, held and shared by name. The pass's resize calls it
	// again: the target is made again only if no other holder has done so at the new size, the framebuffer always.
	// `post`: at the resolved picture's size (TargetDesc::post).
	void screenTarget(Resources& resources, const std::string& name, Held<TextureHandle>& texture, Held<FramebufferHandle>& framebuffer,
		RenderPassHandle renderPass, TextureFormat format = TextureFormat::RGBA16F, int divisor = 1, bool post = false);
	ScreenTarget screenTarget(Resources& resources, const std::string& name, RenderPassHandle renderPass,
		TextureFormat format = TextureFormat::RGBA16F, int divisor = 1, bool post = false);
}
