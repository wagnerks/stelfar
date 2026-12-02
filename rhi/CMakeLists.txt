# The render hardware interface: the interface and its OpenGL and Vulkan backends, with no dependency on
# engine code. Its include root is the engine directory, where only rhi/ holds sources: an include of
# core/, renderModule/ or any other engine module does not resolve here, so the module cannot grow a
# dependency on the engine without the build failing.

file(GLOB SFE_RHI_SOURCES CONFIGURE_DEPENDS
	"${CMAKE_CURRENT_SOURCE_DIR}/*.cpp"
	"${CMAKE_CURRENT_SOURCE_DIR}/*.h"
)

add_library(sfe_rhi STATIC ${SFE_RHI_SOURCES})
set_target_properties(sfe_rhi PROPERTIES CXX_STANDARD 23 FOLDER Engine)

target_include_directories(sfe_rhi
	PUBLIC
		"${ENGINE_PATH}"
		"${ENGINE_PATH}/lib/glfw/include"
	PRIVATE
		"${ENGINE_PATH}/lib/vma"
)

find_package(OpenGL REQUIRED)
# Vulkan and shaderc from the Vulkan SDK when one is installed, built from source otherwise (VulkanFromSource.cmake).
find_package(Vulkan COMPONENTS shaderc_combined)
if(NOT Vulkan_FOUND)
	include(${CMAKE_CURRENT_SOURCE_DIR}/VulkanFromSource.cmake)
elseif(MSVC)
	set_property(TARGET Vulkan::shaderc_combined PROPERTY MAP_IMPORTED_CONFIG_DEBUG Release)
	set_property(TARGET Vulkan::shaderc_combined PROPERTY MAP_IMPORTED_CONFIG_RELWITHDEBINFO Release)
endif()

target_link_libraries(sfe_rhi
	PRIVATE
		Vulkan::Vulkan
		Vulkan::shaderc_combined
		glad
		OpenGL::GL
)

# DLSS through NVIDIA's NGX (VulkanUpscaler): built in where SFE_DLSS_SDK names a copy of the SDK (github.com/NVIDIA/DLSS:
# include/, lib/Windows_x86_64/), or the environment's SFE_DLSS_SDK does; its runtime, nvngx_dlss.dll, is put beside an
# application by sfe_stage_app. None: built without, the engine's own temporal resolve all there is.
set(SFE_DLSS_SDK "$ENV{SFE_DLSS_SDK}" CACHE PATH "A copy of NVIDIA's DLSS SDK; empty builds without DLSS")
set(SFE_DLSS_RUNTIME "" CACHE INTERNAL "The DLSS runtime staged beside an application")
if(MSVC AND SFE_DLSS_SDK AND EXISTS "${SFE_DLSS_SDK}/include/nvsdk_ngx_vk.h")
	target_compile_definitions(sfe_rhi PRIVATE SFE_DLSS=1)
	target_include_directories(sfe_rhi PRIVATE "${SFE_DLSS_SDK}/include")
	# The dynamic runtime's library in every configuration: the engine builds Debug with /MD too.
	target_link_libraries(sfe_rhi PRIVATE "${SFE_DLSS_SDK}/lib/Windows_x86_64/x64/nvsdk_ngx_d.lib")
	set(SFE_DLSS_RUNTIME "${SFE_DLSS_SDK}/lib/Windows_x86_64/rel/nvngx_dlss.dll" CACHE INTERNAL "The DLSS runtime staged beside an application")
	message(STATUS "DLSS: ${SFE_DLSS_SDK}")
else()
	message(STATUS "DLSS: none (SFE_DLSS_SDK)")
endif()

if(MSVC)
	target_link_libraries(sfe_rhi PUBLIC "${ENGINE_PATH}/lib/glfw/glfw3.lib")
elseif(XCODE)
	target_link_libraries(sfe_rhi PUBLIC
		${ENGINE_PATH}/lib/glfw/lib-arm64/libglfw.3.dylib
		${ENGINE_PATH}/lib/glfw/lib-arm64/libglfw3.a
	)
endif()

source_group(TREE ${CMAKE_CURRENT_SOURCE_DIR} FILES ${SFE_RHI_SOURCES})
