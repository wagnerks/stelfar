#include "rhi/RhiFactory.h"

#include "rhi/NullRHI.h"
#include "rhi/OpenGLRHI.h"
#include "rhi/VulkanRHI.h"
#ifdef _WIN32
#include "rhi/D3D11RHI.h"
#include "rhi/D3D12RHI.h"
#endif

namespace SFE::Render {
	std::unique_ptr<RenderHardwareInterface> createRhi(const GraphicsBackend backend) {
		switch (backend) {
		case GraphicsBackend::OpenGL:
			return std::make_unique<OpenGLRHI>();
		case GraphicsBackend::Vulkan:
			return std::make_unique<VulkanRHI>();
		case GraphicsBackend::None:
			return std::make_unique<NullRHI>();
#ifdef _WIN32
		case GraphicsBackend::D3D11:
			return std::make_unique<D3D11RHI>();
		case GraphicsBackend::D3D12:
			return std::make_unique<D3D12RHI>();
#else
		case GraphicsBackend::D3D11:
		case GraphicsBackend::D3D12:
			return nullptr;
#endif
		}
		return nullptr;
	}
}
