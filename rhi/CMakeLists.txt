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
# The loader comes with a graphics card's driver: a computer without one still starts, on another backend or none
# (VulkanRHI::createInstance looks whether it is there).
if(MSVC)
	target_link_options(sfe_rhi INTERFACE "/DELAYLOAD:vulkan-1.dll")
	target_link_libraries(sfe_rhi INTERFACE delayimp)
endif()

# SPIRV-Cross, at the Vulkan SDK release the rest is pinned to: OpenGL is given each shader as its GLSL writer puts the
# SPIR-V back (glslForOpenGl: only what a stage uses declared), and DirectX 11 and 12 as its HLSL writer does.
block()
	if(POLICY CMP0168)
		cmake_policy(SET CMP0168 NEW)
	endif()
	include(FetchContent)
	FetchContent_Declare(spirv_cross
		URL https://github.com/KhronosGroup/SPIRV-Cross/archive/refs/tags/vulkan-sdk-1.4.363.0.tar.gz
		URL_HASH SHA256=f708982e88b763ef5b0394ed468fc2c3628f68cdab89f2e7a946cd628c04e721
		DOWNLOAD_EXTRACT_TIMESTAMP TRUE
		SYSTEM EXCLUDE_FROM_ALL
	)
	set(SPIRV_CROSS_CLI OFF CACHE BOOL "" FORCE)
	set(SPIRV_CROSS_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
	set(SPIRV_CROSS_ENABLE_MSL OFF CACHE BOOL "" FORCE)
	set(SPIRV_CROSS_ENABLE_CPP OFF CACHE BOOL "" FORCE)
	set(SPIRV_CROSS_ENABLE_REFLECT OFF CACHE BOOL "" FORCE)
	set(SPIRV_CROSS_ENABLE_C_API OFF CACHE BOOL "" FORCE)
	set(SPIRV_CROSS_ENABLE_UTIL OFF CACHE BOOL "" FORCE)
	set(SPIRV_CROSS_SHARED OFF CACHE BOOL "" FORCE)
	set(SPIRV_CROSS_STATIC ON CACHE BOOL "" FORCE)
	set(SPIRV_CROSS_SKIP_INSTALL ON CACHE BOOL "" FORCE)
	FetchContent_MakeAvailable(spirv_cross)
endblock()
target_link_libraries(sfe_rhi PRIVATE spirv-cross-glsl spirv-cross-core)

# DirectX 11 and 12 (Windows): the same GLSL as Vulkan, compiled to the same SPIR-V, made HLSL by SPIRV-Cross and that
# compiled by the system's d3dcompiler_47 (DirectX 11, shader model 5.0) or the Windows SDK's DXC (DirectX 12, shader
# model 6).
if(WIN32)
	target_link_libraries(sfe_rhi PRIVATE spirv-cross-hlsl d3d11 d3d12 dxgi dxguid d3dcompiler)

	# DXC is loaded at run time (D3DShaderCompiler.cpp): beside the executable, where sfe_stage_dxc puts the SDK's copy,
	# else from the SDK the engine was built with.
	set(_kits "$ENV{ProgramFiles\(x86\)}/Windows Kits/10/bin")
	set(_dxc_dir "")
	if(CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION AND EXISTS "${_kits}/${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}/x64/dxcompiler.dll")
		set(_dxc_dir "${_kits}/${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}/x64")
	else()
		file(GLOB _found LIST_DIRECTORIES false "${_kits}/*/x64/dxcompiler.dll")
		if(_found)
			list(SORT _found COMPARE NATURAL ORDER DESCENDING)
			list(GET _found 0 _first)
			get_filename_component(_dxc_dir "${_first}" DIRECTORY)
		endif()
	endif()
	if(_dxc_dir)
		file(TO_CMAKE_PATH "${_dxc_dir}" _dxc_dir)
		target_compile_definitions(sfe_rhi PRIVATE SFE_DXC_DIR="${_dxc_dir}")
		set(SFE_DXC_DLLS "${_dxc_dir}/dxcompiler.dll;${_dxc_dir}/dxil.dll" CACHE INTERNAL "DXC beside an executable")
	else()
		message(WARNING "No Windows SDK with dxcompiler.dll: the DirectX 12 backend will need one beside the executable")
		set(SFE_DXC_DLLS "" CACHE INTERNAL "DXC beside an executable")
	endif()
endif()

# Puts DXC beside a target's executable, for the DirectX 12 backend.
function(sfe_stage_dxc tgt)
	if(WIN32 AND SFE_DXC_DLLS)
		add_custom_command(TARGET ${tgt} POST_BUILD
			COMMAND ${CMAKE_COMMAND} -E copy_if_different ${SFE_DXC_DLLS} "$<TARGET_FILE_DIR:${tgt}>/"
			COMMENT "Stage DXC for ${tgt}"
		)
	endif()
endfunction()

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

# GLFW: the engine's own for Windows and the Mac, the system's package anywhere else.
if(WIN32 OR APPLE)
	target_include_directories(sfe_rhi PUBLIC "${ENGINE_PATH}/lib/glfw/include")
endif()
if(MSVC)
	target_link_libraries(sfe_rhi PUBLIC "${ENGINE_PATH}/lib/glfw/glfw3.lib")
elseif(XCODE)
	target_link_libraries(sfe_rhi PUBLIC
		${ENGINE_PATH}/lib/glfw/lib-arm64/libglfw.3.dylib
		${ENGINE_PATH}/lib/glfw/lib-arm64/libglfw3.a
	)
elseif(NOT APPLE)
	find_package(glfw3 3.3 REQUIRED)
	target_link_libraries(sfe_rhi PUBLIC glfw)
endif()

if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
	target_link_libraries(sfe_rhi PRIVATE stdc++exp)  # std::stacktrace (OpenGLRHI): not in libstdc++ itself yet
endif()

source_group(TREE ${CMAKE_CURRENT_SOURCE_DIR} FILES ${SFE_RHI_SOURCES})

# What a shader costs on a graphics card by its driver's own count, with no card in the machine (engine/tools/shader_cost.cpp):
# Mesa's driver's, so Linux's alone. Built when it is asked for: --target shader_cost.
if(UNIX AND NOT APPLE)
	add_executable(shader_cost EXCLUDE_FROM_ALL "${ENGINE_PATH}/tools/shader_cost.cpp")
	target_link_libraries(shader_cost PRIVATE ${ENGINE_NAME} Vulkan::Vulkan spirv-cross-core)
	target_include_directories(shader_cost PRIVATE "${ENGINE_PATH}/src")
	set_target_properties(shader_cost PROPERTIES FOLDER Tools CXX_STANDARD 23 RUNTIME_OUTPUT_DIRECTORY "${SFE_STAGE_ROOT}/shader_cost")
endif()
