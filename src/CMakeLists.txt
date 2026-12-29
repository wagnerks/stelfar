# Add source to this project's executable.
cmake_minimum_required (VERSION 3.10)

file(GLOB_RECURSE SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/*.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/*.hpp"
	"${CMAKE_CURRENT_SOURCE_DIR}/*.cc"
)

set(EXCLUDE_DIR_1 ${CMAKE_CURRENT_SOURCE_DIR}/submodules/JoltPhysics ${CMAKE_CURRENT_SOURCE_DIR}/submodules/ecss ${CMAKE_CURRENT_SOURCE_DIR}/submodules/meshoptimizer ${CMAKE_CURRENT_SOURCE_DIR}/submodules/miniaudio ${CMAKE_CURRENT_SOURCE_DIR}/submodules/enet)
# file(GLOB_RECURSE SUBMODULES_FILES "${CMAKE_CURRENT_SOURCE_DIR}/submodules/*")
# list(REMOVE_ITEM SRC ${SUBMODULES_FILES})
# file(GLOB_RECURSE SUBMODULES_FILES "${CMAKE_CURRENT_SOURCE_DIR}/submodules/ecss/*")
# list(REMOVE_ITEM SRC ${SUBMODULES_FILES})

foreach(EXCLUDE_DIR ${EXCLUDE_DIR_1})
   	file(GLOB_RECURSE EXCLUDE_FILES ${EXCLUDE_DIR}/*)
    list(REMOVE_ITEM SRC ${EXCLUDE_FILES})
endforeach()

list(APPEND SRC "${CMAKE_CURRENT_SOURCE_DIR}/assetsModule/modelModule/mikktspace.c")

if (EDITOR)
	message("-- engine with editor")
else()
	message("-- engine without editor")
endif()

message("-- engine as library")
add_library(${ENGINE_NAME} STATIC ${SRC})
# Extends the RHI value types with the engine's math types; see rhi/RhiTypes.h.
target_compile_definitions(${ENGINE_NAME} PUBLIC SFE_RHI_USER_CONFIG="core/RhiConfig.h")
target_link_libraries(${ENGINE_NAME} PUBLIC sfe_rhi)

if(EDITOR)
	target_compile_definitions(${ENGINE_NAME} PRIVATE EDITOR_ENABLED)
endif()

# The engine is a library. Whoever builds a game with it brings its own executable, links this and puts the engine
# together: Engine::init(config), the modules it wants (core/DefaultSystems.h), its own systems, Engine::start().
source_group(TREE ${CMAKE_CURRENT_SOURCE_DIR} FILES ${SRC})

# What ecss does the same way for every component type is compiled once, in a library of its own, and not again in each
# file that uses a registry, the application's among them.
set(ECSS_BUILD_STATIC ON)
add_subdirectory(submodules/ecss)
target_link_libraries(${ENGINE_NAME} PUBLIC ecss)
set_target_properties(ecss PROPERTIES FOLDER Dependencies)

# Mesh simplification for the LOD chain the loader builds.
add_subdirectory(submodules/meshoptimizer)
target_link_libraries(${ENGINE_NAME} PRIVATE meshoptimizer)

# Audio. miniaudio is one C file; its own CMakeLists also looks for libvorbis/libopus and builds extra nodes, of
# which the engine takes only the reverb, for AudioSystem's reverb.
add_library(miniaudio STATIC
	"${CMAKE_CURRENT_SOURCE_DIR}/submodules/miniaudio/miniaudio.c"
	"${CMAKE_CURRENT_SOURCE_DIR}/submodules/miniaudio/extras/nodes/ma_reverb_node/ma_reverb_node.c"
)
target_include_directories(miniaudio PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/submodules/miniaudio")
target_link_libraries(${ENGINE_NAME} PRIVATE miniaudio)

# Block compression of the textures read from files (TextureHandler): bc7enc's BC7 and rgbcx's BC4, two files of
# bc7enc_rdo. rgbcx takes its smaller table: BC4 does not use it at all.
add_library(bc7enc STATIC
	"${ENGINE_PATH}/lib/bc7enc/bc7enc.cpp"
	"${ENGINE_PATH}/lib/bc7enc/rgbcx.cpp"
)
target_compile_definitions(bc7enc PUBLIC RGBCX_USE_SMALLER_TABLES=1)
target_include_directories(bc7enc PUBLIC "${ENGINE_PATH}/lib/bc7enc")
target_link_libraries(${ENGINE_NAME} PRIVATE bc7enc)

# Videos of what is drawn (Render::VideoRecorder): Windows' Media Foundation, its sink writer and H.264 encoder. Loaded by
# the first video: some editions of Windows have none.
if(WIN32)
	target_link_libraries(${ENGINE_NAME} PRIVATE mfplat mfreadwrite mfuuid)
endif()
if(MSVC)
	target_link_options(${ENGINE_NAME} INTERFACE "/DELAYLOAD:MFPlat.DLL" "/DELAYLOAD:MFReadWrite.dll")
	target_link_libraries(${ENGINE_NAME} INTERFACE delayimp)
endif()

# Online play over UDP (networkModule/EnetTransport). ENet is a handful of C files; its own CMakeLists builds them the
# same way, but also sets up install rules and a shared variant the engine has no use for.
file(GLOB ENET_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/submodules/enet/*.c")
add_library(enet STATIC ${ENET_SOURCES})
target_include_directories(enet PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/submodules/enet/include")
if (WIN32)
	target_link_libraries(enet PUBLIC ws2_32 winmm)
endif()
target_link_libraries(${ENGINE_NAME} PRIVATE enet)

# What ecss leaves in its headers is templated, so every translation unit that opens a view has to
# parse the whole thing, and only a fifth of that is ecss's own code -- the rest is the
# <vector>/<atomic>/<algorithm>/<memory> closure underneath it. Thirty-one files here
# include it, most of them transitively through core/ECSHandler.h.
#
# Worth 32% of compiler front-end time over a six-file sample, and not a net loss on any
# single file in it, including files that never name ecss themselves. Re-check with
# scripts/measure-frontend.ps1 -- and note why that script exists rather than a stopwatch
# on a full build: see the warning in the top-level CMakeLists.txt.
#
# Angle brackets so it is looked up on the include path; a bare name would be taken as a
# path relative to this directory. mikktspace.c opts out rather than the header being
# wrapped in a COMPILE_LANGUAGE genex, because the '>' of <ecss/Registry.h> would close the
# genex early -- and a C compile cannot consume a C++ precompiled header either way.
target_precompile_headers(${ENGINE_NAME} PRIVATE <ecss/Registry.h>)
set_source_files_properties(
	"${CMAKE_CURRENT_SOURCE_DIR}/assetsModule/modelModule/mikktspace.c"
	PROPERTIES SKIP_PRECOMPILE_HEADERS ON
)

target_include_directories(${ENGINE_NAME} PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/submodules/JoltPhysics")
target_include_directories(${ENGINE_NAME} PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
# The shaders' files: a struct a shader and C++ share is written once in one of them (renderModule/GpuShared.h), and an
# application's own shared files include the engine's (sfe_shared.glsl) by name.
target_include_directories(${ENGINE_NAME} PUBLIC "${ENGINE_PATH}/bin/shaders")

target_include_directories(${ENGINE_NAME} PUBLIC "${ENGINE_PATH}/lib/stb")

target_link_libraries(${ENGINE_NAME} LINK_PUBLIC Jolt)

find_package(OpenGL REQUIRED)

# The libraries built ahead. For Windows and the Mac they are the engine's own, lib/; anywhere else the system's packages,
# each with the headers it was built from: jsoncpp, assimp, freetype and GLFW.
if(WIN32 OR APPLE)
	target_include_directories(${ENGINE_NAME} PUBLIC
		"${ENGINE_PATH}/lib/jsoncpp/include"
		"${ENGINE_PATH}/lib/glfw/include"
		"${ENGINE_PATH}/lib/assimp/include"
		"${ENGINE_PATH}/lib/freetype/include"
	)
else()
	find_package(jsoncpp REQUIRED)
	find_package(assimp REQUIRED)
	find_package(Freetype REQUIRED)
	target_link_libraries(${ENGINE_NAME} PUBLIC jsoncpp_lib assimp::assimp Freetype::Freetype)
	if(CMAKE_CXX_COMPILER_ID STREQUAL GNU)
		target_link_libraries(${ENGINE_NAME} PUBLIC stdc++exp)  # std::stacktrace (ecss): not in libstdc++ itself yet
	endif()
	# No Steam Audio there: every call of it fails, and AudioSystem pans, as where it does not start.
	target_sources(${ENGINE_NAME} PRIVATE "${ENGINE_PATH}/lib/steamaudio/absent.cpp")
endif()
target_include_directories(${ENGINE_NAME} PRIVATE "${ENGINE_PATH}/lib/steamaudio/include")


target_link_libraries(${ENGINE_NAME}
	PUBLIC
		glad
		imgui
		OpenGL::GL
	)

# Shared third-party DLLs: IMPORTED location is the source of truth.
# CMake stages them into out/<Config>/ThirdParty; Windows has no rpath.
set(SFE_NATIVE_SHARED_LIBS "")
if(MSVC)
	add_library(sfe_assimp SHARED IMPORTED GLOBAL)
	set_target_properties(sfe_assimp PROPERTIES
		IMPORTED_IMPLIB "${ENGINE_PATH}/lib/assimp/Release/assimp-vc143-mt.lib"
		IMPORTED_LOCATION "${ENGINE_PATH}/lib/assimp/Release/assimp-vc143-mt.dll"
	)
	add_library(sfe_jsoncpp SHARED IMPORTED GLOBAL)
	set_target_properties(sfe_jsoncpp PROPERTIES
		IMPORTED_IMPLIB "${ENGINE_PATH}/lib/jsoncpp/lib/release/jsoncpp.lib"
		IMPORTED_LOCATION "${ENGINE_PATH}/lib/jsoncpp/lib/release/jsoncpp.dll"
	)
	# Steam Audio (Apache 2.0): the HRTF and the air absorption AudioSystem hears world sounds through. Delay-loaded, so
	# a run without an audio device (the None backend, the tests) never loads it.
	add_library(sfe_phonon SHARED IMPORTED GLOBAL)
	set_target_properties(sfe_phonon PROPERTIES
		IMPORTED_IMPLIB "${ENGINE_PATH}/lib/steamaudio/lib/windows-x64/phonon.lib"
		IMPORTED_LOCATION "${ENGINE_PATH}/lib/steamaudio/lib/windows-x64/phonon.dll"
	)
	set(SFE_NATIVE_SHARED_LIBS sfe_assimp sfe_jsoncpp sfe_phonon)
	set(SFE_NATIVE_SHARED_LIBS "${SFE_NATIVE_SHARED_LIBS}" CACHE INTERNAL "Imported native shared libs")
endif()

macro(sfe_stage_app tgt)
	set_target_properties(${tgt} PROPERTIES
		RUNTIME_OUTPUT_DIRECTORY "${SFE_STAGE_ROOT}/${tgt}/$<CONFIG>"
		RUNTIME_OUTPUT_DIRECTORY_DEBUG "${SFE_STAGE_ROOT}/${tgt}/Debug"
		RUNTIME_OUTPUT_DIRECTORY_RELEASE "${SFE_STAGE_ROOT}/${tgt}/Release"
		RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${SFE_STAGE_ROOT}/${tgt}/RelWithDebInfo"
		RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL "${SFE_STAGE_ROOT}/${tgt}/MinSizeRel"
	)
	sfe_stage_dxc(${tgt})
	if(MSVC AND SFE_NATIVE_SHARED_LIBS)
		foreach(_lib ${SFE_NATIVE_SHARED_LIBS})
			target_link_options(${tgt} PRIVATE "/DELAYLOAD:$<TARGET_FILE_NAME:${_lib}>")
		endforeach()
		target_link_libraries(${tgt} PRIVATE delayimp)
		set(_dlls)
		foreach(_lib ${SFE_NATIVE_SHARED_LIBS})
			list(APPEND _dlls "$<TARGET_FILE:${_lib}>")
		endforeach()
		add_custom_command(TARGET ${tgt} POST_BUILD
			COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:${tgt}>/ThirdParty"
			COMMAND ${CMAKE_COMMAND} -E copy_if_different ${_dlls} "$<TARGET_FILE_DIR:${tgt}>/ThirdParty/"
			COMMENT "Stage ThirdParty DLLs for ${tgt}"
		)
	endif()
	# DLSS's runtime (rhi/CMakeLists.txt): NGX looks for it beside the executable.
	if(MSVC AND SFE_DLSS_RUNTIME)
		add_custom_command(TARGET ${tgt} POST_BUILD
			COMMAND ${CMAKE_COMMAND} -E copy_if_different "${SFE_DLSS_RUNTIME}" "$<TARGET_FILE_DIR:${tgt}>/"
			COMMENT "Stage the DLSS runtime for ${tgt}"
		)
	endif()
endmacro()
# A game's executable calls this itself: sfe_stage_app(MyGame) puts the runtime libraries beside it.

# The code that decides what a piece of work comes to, for a cache of that work to be keyed by (core/CodeIdentity.h):
#     sfe_code_identity(MyGame world ROOTS src/World.cpp FOLLOW src/ INCLUDES src [GROUPS src/Soil.cpp "Soil *"] [READERS Mine])
# gives MyGame the constant SFE::CodeIdentity::world, worked out anew by every build (core/code_identity.cmake says what
# each list is) and compiled again only when it changed. Paths are the caller's own.
function(sfe_code_identity tgt name)
	cmake_parse_arguments(PARSE_ARGV 2 _of "PORTABLE" "" "ROOTS;FOLLOW;INCLUDES;GROUPS;READERS")
	set(_dir "${CMAKE_CURRENT_BINARY_DIR}/code_identity")
	set(NAME "${name}")
	set(OUT "${_dir}/${name}.cpp")
	foreach(_list ROOTS FOLLOW INCLUDES)
		set(${_list} "")
		foreach(_path IN LISTS _of_${_list})
			# Not get_filename_component: a FOLLOW may be the beginning of a name, and its last / counts.
			if(NOT IS_ABSOLUTE "${_path}")
				set(_path "${CMAKE_CURRENT_SOURCE_DIR}/${_path}")
			endif()
			list(APPEND ${_list} "${_path}")
		endforeach()
	endforeach()
	set(GROUPS "")
	while(_of_GROUPS)
		list(POP_FRONT _of_GROUPS _path _group)
		list(APPEND GROUPS "${CMAKE_CURRENT_SOURCE_DIR}/${_path}" "${_group}")
	endwhile()
	set(READERS "${_of_READERS}")
	set(PORTABLE "${_of_PORTABLE}")
	set(SALT "${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}")
	set(_text "")
	foreach(_variable NAME OUT ROOTS FOLLOW INCLUDES GROUPS READERS PORTABLE SALT)
		string(APPEND _text "set(${_variable} [==[${${_variable}}]==])\n")
	endforeach()
	file(CONFIGURE OUTPUT "${_dir}/${name}.settings.cmake" CONTENT "${_text}" @ONLY)
	set(_run "${CMAKE_COMMAND}" "-DSETTINGS=${_dir}/${name}.settings.cmake" -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/core/code_identity.cmake")
	execute_process(COMMAND ${_run} COMMAND_ERROR_IS_FATAL ANY)
	add_custom_target(${tgt}_code_${name} COMMAND ${_run} BYPRODUCTS "${OUT}" VERBATIM COMMENT "The code of ${name}")
	set_target_properties(${tgt}_code_${name} PROPERTIES FOLDER Generated)
	target_sources(${tgt} PRIVATE "${OUT}")
	add_dependencies(${tgt} ${tgt}_code_${name})
endfunction()

if(MSVC)
	target_compile_definitions(${ENGINE_NAME} PRIVATE UNICODE _UNICODE _WIN32_WINNT=0x0A00)

	target_link_libraries(${ENGINE_NAME}
	PUBLIC
		"${ENGINE_PATH}/lib/glfw/glfw3.lib"
		ws2_32
		"${ENGINE_PATH}/lib/freetype/lib/win/release/freetype.lib"
		sfe_jsoncpp
		sfe_assimp
		sfe_phonon
		MSVCRT
	)

	set(CMAKE_EXE_LINKER_FLAGS "/NODEFAULTLIB:MSVCRT")
	set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} /SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup")
	set(CMAKE_EXE_LINKER_FLAGS_RELEASE "${CMAKE_EXE_LINKER_FLAGS} /SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup")
elseif(XCODE)
	set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -std=c++20")
	add_definitions(-std=c++20)

	target_link_libraries(${ENGINE_NAME}
	PUBLIC
		${ENGINE_PATH}/lib/glfw/lib-arm64/libglfw.3.dylib
		${ENGINE_PATH}/lib/glfw/lib-arm64/libglfw3.a
		pthread
	debug
		${ENGINE_PATH}/lib/jsoncpp/lib/macos/debug/libjsoncpp.dylib
		optimized
		${ENGINE_PATH}/lib/jsoncpp/lib/macos/release/libjsoncpp.dylib
		debug
		${ENGINE_PATH}/lib/assimp/macos/debug/libassimpd.dylib
		optimized
		${ENGINE_PATH}/lib/assimp/macos/release/libassimp.dylib
	)
endif()


# RHI conformance suite. Off by default: it fetches googletest and needs a GPU, neither of which
# an ordinary build of the engine should pay for. Same shape as the ecss suite next door.
option(SFE_BUILD_RHI_TESTS "Build the RHI conformance tests" OFF)
# Engine unit tests: the engine on the None backend, no window and no GPU, with a fixed frame step.
option(SFE_BUILD_ENGINE_TESTS "Build the engine unit tests (no rendering)" OFF)

if(SFE_BUILD_RHI_TESTS OR SFE_BUILD_ENGINE_TESTS)
	include(CTest)
	include(FetchContent)
	set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
	FetchContent_Declare(
		googletest
		URL https://github.com/google/googletest/archive/refs/tags/v1.17.0.zip
		UPDATE_DISCONNECTED TRUE
		DOWNLOAD_EXTRACT_TIMESTAMP TRUE
	)
	set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
	set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
	FetchContent_MakeAvailable(googletest)
endif()

if(SFE_BUILD_RHI_TESTS)
	file(GLOB RHI_TEST_SOURCES CONFIGURE_DEPENDS "${ENGINE_PATH}/tests/*.cpp")
	add_executable(rhi_tests ${RHI_TEST_SOURCES})
	# Links the RHI and nothing else of the engine. The tests borrow only the header-only math types, through
	# the same RhiTypes extension the engine uses, for their push-constant structs.
	# bc7enc: the compressed levels are encoded as TextureHandler encodes them.
	target_link_libraries(rhi_tests PRIVATE sfe_rhi gtest bc7enc)
	target_include_directories(rhi_tests PRIVATE
		"${ENGINE_PATH}/tests"
		"${CMAKE_CURRENT_SOURCE_DIR}"
	)
	target_compile_definitions(rhi_tests PRIVATE SFE_RHI_USER_CONFIG="core/RhiConfig.h")
	set_target_properties(rhi_tests PROPERTIES CXX_STANDARD 23)
	# A console subsystem, unlike the editor: the suite reports through stdout.
	if(MSVC)
		set_target_properties(rhi_tests PROPERTIES LINK_FLAGS "/SUBSYSTEM:CONSOLE")
		# The project links with /NODEFAULTLIB:MSVCRT and names the CRT explicitly; the engine target does
		# that for its consumers, and the suite no longer links the engine.
		target_link_libraries(rhi_tests PRIVATE MSVCRT)
	endif()
	set_target_properties(rhi_tests PROPERTIES
		RUNTIME_OUTPUT_DIRECTORY "${SFE_STAGE_ROOT}/rhi_tests/$<CONFIG>"
		RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${SFE_STAGE_ROOT}/rhi_tests/RelWithDebInfo"
		RUNTIME_OUTPUT_DIRECTORY_RELEASE "${SFE_STAGE_ROOT}/rhi_tests/Release"
		RUNTIME_OUTPUT_DIRECTORY_DEBUG "${SFE_STAGE_ROOT}/rhi_tests/Debug"
	)
	# The tests load their shaders through relative paths, so they only run from the asset root.
	set_target_properties(rhi_tests PROPERTIES VS_DEBUGGER_WORKING_DIRECTORY "${ENGINE_PATH}/bin")
	# Its own shaders read from engine/tests/assets, the engine's (sfe.glsl, which they include) from engine/bin (the
	# working directory); what it compiles of them cached in the build's folder.
	target_compile_definitions(rhi_tests PRIVATE SFE_RHI_TESTS_SHADER_CACHE="${CMAKE_CURRENT_BINARY_DIR}/rhi_tests_shader_cache"
		SFE_RHI_TESTS_ASSETS="${ENGINE_PATH}/tests/assets")
	sfe_stage_dxc(rhi_tests)
	add_test(NAME rhi_tests COMMAND rhi_tests WORKING_DIRECTORY "${ENGINE_PATH}/bin")
endif()

if(SFE_BUILD_ENGINE_TESTS)
	file(GLOB ENGINE_TEST_SOURCES CONFIGURE_DEPENDS "${ENGINE_PATH}/tests/engine/*.cpp")
	# Left out of the default build: built when its target is asked for (--target engine_tests); ctest runs it once
	# built.
	add_executable(engine_tests EXCLUDE_FROM_ALL ${ENGINE_TEST_SOURCES})
	# ENet for its sockets, which the network's tests cut a session's way with (DatagramRelay).
	target_link_libraries(engine_tests PRIVATE ${ENGINE_NAME} gtest enet)
	target_include_directories(engine_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${ENGINE_PATH}/tests/engine")
	set_target_properties(engine_tests PROPERTIES
		FOLDER Engine
		CXX_STANDARD 23
		VS_DEBUGGER_WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
	)
	if(MSVC)
		set_target_properties(engine_tests PROPERTIES LINK_FLAGS "/SUBSYSTEM:CONSOLE")
		# The hot patcher reads where each symbol went from the map beside the program (hotPatchModule/LinkerMap.h).
		target_link_options(engine_tests PRIVATE "/MAP:$<TARGET_FILE_DIR:engine_tests>/engine_tests.map")
	endif()
	# What the hot patch test patches (tests/engine/hotPatch/Subject.cpp): in the tests as its version 1, and as 2 to 5,
	# object files of their own built with them, which the test links into itself as it runs (HotPatchTests.cpp). Windows'
	# only, as hot patching is. 3 and 5 are compiled from a copy in another folder, as an object file out of a compiler's
	# cache is another checkout's: the compiler names a file's anonymous namespace by where the file lies.
	if(WIN32)
		set(_elsewhere "${CMAKE_CURRENT_BINARY_DIR}/hot_patch_elsewhere/Subject.cpp")
		configure_file("${ENGINE_PATH}/tests/engine/hotPatch/Subject.cpp" "${_elsewhere}" COPYONLY)
		target_sources(engine_tests PRIVATE "${ENGINE_PATH}/tests/engine/hotPatch/Subject.cpp")
		foreach(_version 2 3 4 5)
			set(_subject "${ENGINE_PATH}/tests/engine/hotPatch/Subject.cpp")
			if(_version EQUAL 3 OR _version EQUAL 5)
				set(_subject "${_elsewhere}")
			endif()
			add_library(engine_tests_hot_patch_v${_version} OBJECT EXCLUDE_FROM_ALL "${_subject}")
			target_compile_definitions(engine_tests_hot_patch_v${_version} PRIVATE SFE_HOT_PATCH_VERSION=${_version})
			set_target_properties(engine_tests_hot_patch_v${_version} PROPERTIES FOLDER Engine CXX_STANDARD 23)
			add_dependencies(engine_tests engine_tests_hot_patch_v${_version})
		endforeach()
	endif()
	# Folders are told only to the files that name them: in every file's flags they would keep the compiler's cache from
	# knowing a file for the same one of another checkout.
	set_source_files_properties("${ENGINE_PATH}/tests/engine/HotPatchTests.cpp" PROPERTIES COMPILE_DEFINITIONS
		"SFE_HOT_PATCH_OBJECTS=\"${CMAKE_CURRENT_BINARY_DIR}\";SFE_HOT_PATCH_CONFIG=\"$<CONFIG>\"")
	# Links the whole engine, so it needs the native DLLs next to it like the apps.
	sfe_stage_app(engine_tests)
	# The engine's content read from engine/bin, the tests' own (engine/tests/assets) laid in a folder of the build's,
	# where all the run writes goes (EngineTestMain.cpp): nothing is written into the engine's sources.
	set_source_files_properties("${ENGINE_PATH}/tests/engine/EngineTestMain.cpp" PROPERTIES COMPILE_DEFINITIONS
		"SFE_ENGINE_TESTS_ENGINE_CONTENT=\"${ENGINE_PATH}/bin\";SFE_ENGINE_TESTS_ASSETS=\"${ENGINE_PATH}/tests/assets\";SFE_ENGINE_TESTS_ROOT=\"${CMAKE_CURRENT_BINARY_DIR}/engine_tests_root\"")
	set_source_files_properties("${ENGINE_PATH}/tests/engine/CodeIdentityTests.cpp" PROPERTIES COMPILE_DEFINITIONS
		"SFE_ENGINE_TESTS_CMAKE=\"${CMAKE_COMMAND}\";SFE_ENGINE_TESTS_CODE_IDENTITY=\"${CMAKE_CURRENT_SOURCE_DIR}/core/code_identity.cmake\"")
	add_test(NAME engine_tests COMMAND engine_tests WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
endif()
