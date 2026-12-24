cmake_minimum_required (VERSION 3.10)

project ("StelForgeEngine")

# ctest only walks subdirectories whose ancestors also have testing enabled, so the
# root has to say so even though the suites themselves are declared further down.
enable_testing()

if(MSVC)
	foreach(_lang C CXX)
		string(REPLACE "/MDd" "/MD" CMAKE_${_lang}_FLAGS_DEBUG "${CMAKE_${_lang}_FLAGS_DEBUG}")
		string(REPLACE "/MTd" "/MT" CMAKE_${_lang}_FLAGS_DEBUG "${CMAKE_${_lang}_FLAGS_DEBUG}")
		# RelWithDebInfo inlines what Release does. CMake's /Ob1 leaves out every function not written inline, the
		# standard library's among them: a walk over three components of ecss took four times as long.
		string(REPLACE "/Ob1" "/Ob2" CMAKE_${_lang}_FLAGS_RELWITHDEBINFO "${CMAKE_${_lang}_FLAGS_RELWITHDEBINFO}")
	endforeach()
endif()

set(ENGINE_NAME StelForgeEngine)
set(ENGINE_PATH ${CMAKE_CURRENT_SOURCE_DIR})
if(NOT SFE_STAGE_ROOT)
	set(SFE_STAGE_ROOT "${ENGINE_PATH}/out")
endif()

set(XCODE FALSE)
if(CMAKE_GENERATOR STREQUAL Xcode)
	set(XCODE TRUE)
endif()

add_subdirectory(lib/glad/)
add_subdirectory(lib/imgui/)

add_subdirectory(rhi)
add_subdirectory(src)
# Jolt, the library alone: its own Build/CMakeLists.txt replaces the configuration list (no RelWithDebInfo) and the
# compiler flags. Baseline SSE2 and the dynamic runtime, like the rest of the engine. The same to the bit on every system:
# two machines that let the same things fall find them lying alike (it costs nothing on the baseline: what it goes without is
# the instructions above it).
set(PHYSICS_REPO_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/src/submodules/JoltPhysics)
set(OBJECT_LAYER_BITS 16)
set(CROSS_PLATFORM_DETERMINISTIC ON)
include(${PHYSICS_REPO_ROOT}/Jolt/Jolt.cmake)
# No product and sum rounded once for what is written as two (MSVC's own default): with it on numbers would hang on the
# instructions the build is for.
if(NOT MSVC)
	target_compile_options(Jolt PUBLIC -ffp-contract=off)
endif()

set_property(TARGET ${ENGINE_NAME} PROPERTY VS_DEBUGGER_WORKING_DIRECTORY ${ENGINE_PATH}/bin)
set_property(TARGET ${ENGINE_NAME} PROPERTY WORKING_DIRECTORY ${ENGINE_PATH}/bin)
set_property(TARGET ${ENGINE_NAME} PROPERTY CXX_STANDARD 23)

if(XCODE)
	set_target_properties(${ENGINE_NAME} PROPERTIES
		XCODE_ATTRIBUTE_CONFIGURATION_BUILD_DIR "${ENGINE_PATH}/bin")
endif()

set_property(GLOBAL PROPERTY USE_FOLDERS ON)

set_target_properties(glad imgui PROPERTIES FOLDER Dependencies)

set_target_properties(${ENGINE_NAME} PROPERTIES
	FOLDER Engine
	DEBUG_POSTFIX "-d"
)

#set_property(DIRECTORY PROPERTY VS_STARTUP_PROJECT ${CMAKE_PROJECT_NAME})