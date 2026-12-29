#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "rhi/RenderHardwareInterface.h"

namespace SFE::Render {
	// The application's frame data: descriptor set 3 of every pipeline that takes it, bindings 40-95, declared by the
	// application before the renderer is made (2D textures, 2D array textures, storage buffers and one uniform block).
	// The bindings past them, 96-103, are the engine's own, for what of its data every one of those pipelines reads (the
	// decals'): the application cannot take one, nor the engine one of the application's.
	// A pass whose shaders compile an application's hook (sfe_user_*.glsl) or read the set lays it out (extend) and binds
	// it (bind); producers publish into it in their prepare(); RenderSystem makes, writes and frees it.
	class UserFrameSet {
	public:
		static constexpr uint32_t kSet = 3;
		static constexpr uint32_t kFirstBinding = 40;
		static constexpr uint32_t kLastBinding = 95;
		static constexpr uint32_t kFirstOwn = 96;
		static constexpr uint32_t kLastOwn = 103;

		enum class Kind : uint8_t { Texture2D, Texture2DArray, StorageBuffer, UniformBlock };
		// What a texture binding holds while nothing is published: one texel (one layer) of RGBA8 0 or 255.
		enum class Fill : uint8_t { Zero, White };
		struct Binding {
			uint32_t binding = 0;
			Kind kind = Kind::Texture2D;
			Fill fill = Fill::Zero;  // textures only
			uint32_t bytes = 0;      // UniformBlock: the block's size; StorageBuffer: its zero fallback's size; a multiple of 16
			const char* name = "";   // for messages
		};

		// The one RenderSystem makes and the application declares on.
		static UserFrameSet& instance();

		// Before the renderer is made, main thread. False, logged (LOG_ERROR "UserFrameSet: ..."), for a binding outside
		// 40-95, one declared already, a second UniformBlock, a block or buffer of 0 bytes or not a multiple of 16, or
		// after create(). The block's CPU copy (zeros) exists from its declaration on.
		bool declare(const Binding& binding);
		// The engine's own, by the same rules within kFirstOwn-kLastOwn; one declared already as it is asked now stands.
		bool declareOwn(const Binding& binding);
		const std::vector<Binding>& declared() const; // in binding order

		// RenderSystem's constructor, before any pass is made: the layout (every declared binding, every stage that
		// draws -- Vertex, TessControl, TessEval, Geometry, Fragment -- and Compute), an empty layout for the indices below kSet, one sampler (linear, clamp) and one fallback
		// per (texture kind, fill), one zero buffer per StorageBuffer binding, and per frame slot a set and a block
		// buffer (Uniform, CpuAccess::Write); every binding of every slot's set written with its fallback (a block binding
		// with its slot's buffer). Main thread.
		void create(RenderHardwareInterface& rhi, uint32_t frameSlots);
		// ~RenderSystem, before the RHI goes, and as the device is let go of (Render::DeviceLife): everything create() made,
		// and what was published -- its producers' objects, which they let go of with it and publish again as they make
		// them anew; declarations and the block's bytes stay.
		void destroy();
		// Every declaration forgotten, the application's and the engine's: a world taken down (WorldState), the next one
		// declares its own. After destroy.
		void forget();
		bool created() const;

		// A pass's init, before it creates a pipeline from `desc`: the empty layout at every index below kSet the desc
		// leaves free, the user layout at kSet. A desc that already has it there is left as it is; one with another
		// layout at kSet or more, or a call before create(), is logged and left as it is.
		void extend(GraphicsPipelineDesc& desc) const;
		// The same for a compute pipeline: a dispatch that reads what the application publishes (a map it works out once
		// from the application's own, for the draws after it to read), bound as a draw's is (bind).
		void extend(ComputePipelineDesc& desc) const;
		// After the pass has bound its own sets for a draw of a pipeline made from an extended desc (Vulkan keeps a
		// higher set only while the lower ones are bound with a compatible layout, so after, not before): this frame
		// slot's set at kSet, a call of its own (firstSet 3, count 1, no dynamic offsets). Nothing before create().
		void bind(CommandListHandle cmd, PipelineHandle pipeline) const;

		// Producers, any thread -- a system on the main thread, a pass's prepare on the device's: what `binding` holds from
		// now on, until published again or unpublished, the frame being recorded among it. A binding not declared, or of
		// another kind, is logged once and ignored. Both only record what is published (write() acts on it), so they work
		// before create() and after destroy() too: a producer that frees what it published unpublishes it first, in its
		// destructor as well.
		void publish(uint32_t binding, TextureHandle texture, SamplerHandle sampler);
		void publish(uint32_t binding, BufferHandle buffer, size_t offset = 0, size_t range = 0);
		void unpublish(uint32_t binding); // back to its fallback
		// The block's bytes [offset, offset + bytes) in its CPU copy, uploaded whole once a frame by write(): each
		// producer writes its own part, and a part nobody writes again keeps its last bytes. Out of range or no block
		// declared: logged, ignored. Any thread: a system or a pass's gather on the main thread, a pass's prepare on the
		// device's (Render::DeviceThread) -- what the device's thread writes reaches the frame it records too.
		void writeBlock(size_t offset, const void* data, size_t bytes);
		void readBlock(size_t offset, void* out, size_t bytes) const;
		// RenderSystem, main thread, once the frame's passes have gathered: the block as it is now taken for the frame,
		// which write() sends. What the main thread writes after it goes to the next frame: the systems go on with that one
		// while the device's thread records this one.
		void stage();

		// RenderSystem, after every pass's prepare and before the frame's commands: this slot's block buffer given the
		// block as staged (with what the device's thread wrote since), and this slot's set given what each binding holds
		// now, a binding rewritten only when that changed.
		void write();

		// For tests: the texture's or buffer's id slot `slot`'s set was last written with at `binding` (0xFFFFFFFF none);
		// the layouts; the layout's desc; the RHI objects create() made that destroy() has not freed.
		uint32_t writtenId(uint32_t slot, uint32_t binding) const;
		DescriptorSetLayoutHandle layout() const;
		DescriptorSetLayoutHandle emptyLayout() const;
		const DescriptorSetLayoutDesc& layoutDesc() const;
		size_t ownedObjects() const;

	private:
		static constexpr size_t kBindings = kLastOwn - kFirstBinding + 1;
		static constexpr uint32_t kNone = 0xFFFFFFFFu;

		bool declareWithin(const Binding& binding, uint32_t first, uint32_t last);
		// extend()'s: a pipeline's set layouts given the user layout at kSet.
		void extendLayouts(std::vector<DescriptorSetLayoutHandle>& layouts) const;

		// What a binding holds, published or its fallback: a texture with its sampler, or a buffer's range.
		struct Held {
			uint32_t id = kNone;
			uint32_t sampler = kNone;
			size_t offset = 0;
			size_t range = 0;
			bool operator==(const Held&) const = default;
		};
		struct Published {
			bool texture = false; // which of the two publish() calls gave it
			bool buffer = false;
			TextureHandle image{};
			SamplerHandle sampler{};
			BufferHandle data{};
			size_t offset = 0;
			size_t range = 0;
		};

		const Binding* find(uint32_t binding) const;
		using Bindings = std::array<Published, kBindings>;
		// What `binding` is to hold in slot `slot`'s set: what is published of `all`, else its fallback.
		Held target(const Binding& binding, uint32_t slot, const Bindings& all) const;
		void writeSlot(uint32_t slot, const Bindings& all);
		uint32_t slot() const;
		// LOG_ERROR once per (binding, what).
		void sayOnce(uint32_t binding, int what, const char* message) const;

		std::vector<Binding> mDeclared;
		mutable std::mutex mGivenMutex;   // the three below, given from either thread
		Bindings mPublished{};
		std::vector<uint8_t> mBlock;      // the uniform block's CPU copy, as its producers write it
		std::vector<uint8_t> mFrameBlock; // as stage() took it for the frame, with the device's thread's writes since
		uint32_t mBlockBinding = kNone;

		RenderHardwareInterface* mRhi = nullptr;
		uint32_t mSlots = 0;
		DescriptorSetLayoutDesc mLayoutDesc;
		DescriptorSetLayoutHandle mLayout{};
		DescriptorSetLayoutHandle mEmptyLayout{};
		SamplerHandle mSampler{};
		std::array<std::array<TextureHandle, 2>, 2> mFallbacks{}; // [Texture2D, Texture2DArray][Zero, White]
		std::array<BufferHandle, kBindings> mZeroBuffers{};       // a StorageBuffer binding's fallback
		std::vector<DescriptorSetHandle> mSets;                    // a frame slot's
		std::vector<BufferHandle> mBlockBuffers;                   // a frame slot's
		std::vector<std::array<Held, kBindings>> mWritten;         // a frame slot's set, as last written
		mutable std::mutex mSaidMutex;
		mutable std::set<std::pair<uint32_t, int>> mSaid;
	};
}
