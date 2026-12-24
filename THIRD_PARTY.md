# Third-party code

The engine's own code is under the MIT licence ([LICENSE](LICENSE)). What it is built with stays under its authors' licences.
A program made with the engine carries these libraries in it or beside it, so give their notices with it.

## In this repository

| Library | Licence | Where its text is |
|---|---|---|
| assimp (built binaries, headers) | BSD-3-Clause | [lib/assimp/LICENSE](lib/assimp/LICENSE) |
| bc7enc_rdo (bc7enc, rgbcx) | MIT or public domain | [lib/bc7enc/LICENSE](lib/bc7enc/LICENSE) |
| blink (reworked in the hot patcher) | BSD-2-Clause | [src/hotPatchModule/LICENSE-blink.md](src/hotPatchModule/LICENSE-blink.md) |
| FDLIBM (parts of the portable sines and powers) | Sun Microsystems' notice | [src/mathModule/PortableMath.h](src/mathModule/PortableMath.h) |
| FreeType (built binaries, headers) | FreeType License, the one of its two chosen here | [lib/freetype/FTL.TXT](lib/freetype/FTL.TXT) |
| glad (the loader it generated) and khrplatform.h | none on what glad generates; the Khronos notice (as MIT) | [lib/glad/include/KHR/khrplatform.h](lib/glad/include/KHR/khrplatform.h) |
| GLFW (built binaries, headers) | zlib | [lib/glfw/LICENSE.md](lib/glfw/LICENSE.md) |
| JsonCpp (built binaries, headers) | MIT or public domain | [lib/jsoncpp/LICENSE](lib/jsoncpp/LICENSE) |
| mikktspace | zlib | [src/assetsModule/modelModule/mikktspace.h](src/assetsModule/modelModule/mikktspace.h) |
| Steam Audio (built binaries, headers) | Apache-2.0 | [lib/steamaudio/LICENSE.md](lib/steamaudio/LICENSE.md), and what is in it: [THIRDPARTY.md](lib/steamaudio/THIRDPARTY.md) |
| stb_image | MIT or public domain | the end of [lib/stb/stb_image.h](lib/stb/stb_image.h) |
| Vulkan Memory Allocator | MIT | the head of [lib/vma/vk_mem_alloc.h](lib/vma/vk_mem_alloc.h) |

## Submodules

Each has its licence in its own folder, but myPhysicsEngine: that is under the engine's own [LICENSE](LICENSE).

| Library | Licence |
|---|---|
| Dear ImGui (`lib/imgui`) | MIT |
| ECSS (`src/submodules/ecss`), myPhysicsEngine (`src/submodules/myPhysicsEngine`) | MIT, by the engine's author |
| ENet (`src/submodules/enet`) | MIT |
| Jolt Physics (`src/submodules/JoltPhysics`) | MIT |
| meshoptimizer (`src/submodules/meshoptimizer`) | MIT |
| miniaudio (`src/submodules/miniaudio`) | public domain or MIT-0 |

## Fetched by the build

Not in the repository; each archive has its licence in it.

| Library | Licence |
|---|---|
| glslang | BSD-3-Clause and others, listed in its LICENSE.txt |
| GoogleTest (the tests only) | BSD-3-Clause |
| shaderc, SPIRV-Cross, SPIRV-Tools, Vulkan-Loader | Apache-2.0 |
| SPIRV-Headers | MIT and others, listed in its LICENSE |
| Vulkan-Headers | Apache-2.0 or MIT |

## Taken from elsewhere, when there

NVIDIA's DLSS (`SFE_DLSS_SDK`) and Microsoft's DirectX shader compiler (from the Windows SDK) are neither here nor fetched.
A program that ships them does so under NVIDIA's and Microsoft's own terms.

## Pictures and models

The scenes in `docs/images` are made with models under CC BY 4.0, their authors named in the [README](README.md). The tests'
models (`tests/data`) are the engine's own, made by `tests/data/make_models.py`.
