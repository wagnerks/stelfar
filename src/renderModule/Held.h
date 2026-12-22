#pragma once

#include <memory>
#include <vector>

#include "rhi/RenderHardwareInterface.h"

namespace SFE::Render {
	class Resources;

	// What the last holder of a handle does with it: the RHI's destroy of its kind, while there is an engine with an RHI
	// to do it (none after the engine has gone, when the RHI took everything with it). Main thread.
	void release(TextureHandle handle);
	void release(BufferHandle handle);
	void release(SamplerHandle handle);
	void release(PipelineHandle handle);
	void release(RenderPassHandle handle);
	void release(FramebufferHandle handle);
	void release(DescriptorSetLayoutHandle handle);
	void release(DescriptorSetHandle handle);
	void release(ShaderModuleHandle handle);

	// One RHI object held as a shared_ptr holds what it points at: copies share it, and the last one to go destroys it
	// (release). A pass that holds every object it makes this way frees all of them when it goes, with no destructor of
	// its own to forget one in; an object two holders share lives while either does. Read as the handle it holds, so the
	// calls that take a handle take it as they are.
	template <typename H>
	class Held {
	public:
		Held() = default;
		// `handle`, just made, held from here; an empty one holds nothing.
		explicit Held(const H handle) {
			if (handle) {
				mSlot = std::shared_ptr<H>(new H(handle), [](H* held) {
					release(*held);
					delete held;
				});
			}
		}

		H get() const { return mSlot ? *mSlot : H{}; }
		// Where the handle is kept, for a call that takes handles by their address (cmdBindDescriptorSets): good while it
		// is held.
		const H* address() const {
			static const H none{};
			return mSlot ? mSlot.get() : &none;
		}
		operator H() const { return get(); }
		explicit operator bool() const { return static_cast<bool>(get()); }
		// How many hold it, 0 for none.
		long holders() const { return mSlot.use_count(); }
		// Let go of here; destroyed if this was its last holder.
		void reset() { mSlot.reset(); }

	private:
		// The registry remakes a shared target in its slot (Resources::target), for every holder at once.
		friend class Resources;
		std::shared_ptr<H> mSlot;
	};

	// Let go of by hand, as release does, and left empty: what a pass keeping raw handles lets go of as it goes (its
	// destructor), each one it still holds. A handle; each element of a vector, an array or a C array; each value of a map.
	template <typename H>
		requires requires(H handle) { release(handle); }
	void letGo(H& handle) {
		if (handle) {
			release(handle);
		}
		handle = H{};
	}
	template <typename T, size_t N>
	void letGo(T (&many)[N]) {
		for (auto& one : many) {
			letGo(one);
		}
	}
	template <typename R>
		requires requires(R& range) { range.begin()->second; }
	void letGo(R& map) {
		for (auto& [key, one] : map) {
			letGo(one);
		}
		map.clear();
	}
	template <typename R>
		requires requires(R& range) { range.begin(); range.end(); } && (!requires(R& range) { range.begin()->second; })
	void letGo(R& many) {
		for (auto& one : many) {
			letGo(one);
		}
		if constexpr (requires { many.clear(); }) {
			many.clear();
		}
	}
	template <typename... T>
		requires (sizeof...(T) > 1)
	void letGo(T&... all) {
		(letGo(all), ...);
	}

	// `handle`, just made, held: `mPipeline = own(rhi->createGraphicsPipeline(desc))`.
	template <typename H>
	Held<H> own(const H handle) {
		return Held<H>(handle);
	}

	// `handle` held in `into` and given back, for what a pass makes several of as it goes (the modules its pipelines are
	// made of): `desc.shaders.vertex = keep(mShaders, rhi->loadShader(...))`.
	template <typename H>
	H keep(std::vector<Held<H>>& into, const H handle) {
		into.push_back(own(handle));
		return handle;
	}
}
