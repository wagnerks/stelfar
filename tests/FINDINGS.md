# Findings from the RHI suite (engine side, not test work)

Raised by the tests, out of scope for the agent that hit them. Each needs a decision before it
becomes a contract the passes rely on by accident.

- Both OpenGL bind paths need the pipeline first. `execBindVertexBuffer`
  (`src/renderModule/OpenGLRHI.cpp:633`) reads the stride from the currently bound pipeline, and
  `execBindIndexBuffer` (`:664`) calls `glVertexArrayElementBuffer` on that pipeline's VAO, so a
  bind recorded *before* `cmdBindPipeline` is silently dropped — the index path still stashes the
  type but resets the offset to 0, so a non-zero bind offset is lost quietly too. Vulkan has no such
  requirement, so that order works on one backend and draws nothing on the other, with no
  diagnostic. Either the interface documents the order or OpenGL defers the bind.
- The same function treats `cmdBindVertexBuffer`'s `slot` as an *index into* `layout.bindings`,
  while Vulkan passes it straight through as the binding number. These agree only while
  `bindings[i].binding == i`.
- `firstInstance` was accepted and dropped on OpenGL: `execDraw` and `execDrawIndexed` called
  `glDrawArraysInstanced` / `glDrawElementsInstanced[BaseVertex]`, none of which has a base
  instance, while Vulkan passed it to `vkCmdDraw`. Fixed — both now take the `*BaseInstance` entry
  points when `firstInstance != 0`, and the instancing test pins it.
- `OpenGLRHI::execDrawIndexedIndirect` (`src/renderModule/OpenGLRHI.cpp:809`) ignores
  `m_currentIndexOffset`, the byte offset given to `cmdBindIndexBuffer`. `execDrawIndexed` folds it
  into the index pointer and Vulkan applies it on both paths, so an indexed *indirect* draw with a
  non-zero bind offset reads the wrong indices on OpenGL and the right ones on Vulkan. Not a
  one-liner: GL's indirect entry points take no index pointer at all, so the offset would have to
  move into the record's `firstIndex`, which is GPU memory the RHI does not own. Decide whether the
  interface forbids the combination or the backend patches around it.
- Vulkan created its device without `drawIndirectFirstInstance`, which the spec requires for a
  non-zero `firstInstance` inside an indirect record (the direct `vkCmdDraw` path does not need it).
  The indirect instancing test passed only because this driver honoured it anyway. Fixed — enabled
  alongside `multiDrawIndirect` in `VulkanRHI.cpp`, gated on support as the others are.
- `BlendStateDesc` has no separate alpha factors and no blend op, so both backends blend alpha with
  the colour factors and a standard over-draw cannot preserve the destination alpha. The backends
  agree, so nothing fails; it is a gap in what the interface can express, not a bug.
- `CompareOp::None` means opposite things in the two structs that take it. In `SamplerDesc` it means
  "comparison off" and both backends honour that (`GL_NONE` / `compareEnable = VK_FALSE`); in
  `DepthStencilStateDesc` both backends fall through to always-pass. Nothing sets it there today, so
  nothing fails, but one enumerator reading "off" in one struct and "on, unconditionally" in another
  is a trap. Either the depth state should reject it or it should mean `depthTest = false`.
- `DepthStencilStateDesc{ depthTest = false, depthWrite = true }` is a silently ineffective request:
  OpenGL stops updating the buffer once `GL_DEPTH_TEST` is disabled regardless of `glDepthMask`, and
  Vulkan ignores `depthWriteEnable` when `depthTestEnable` is false. The struct can express
  depth-only writes with no test; neither backend does it. Same shape as the `CompareOp::None` trap.
- A degenerate `cmdSetScissor` diverged: OpenGL rejects everything (`glScissor(0,0,0,0)` with the
  test on), while the Vulkan path substituted a 1x1 rect at the origin, so "draw nothing" drew one
  pixel there. Fixed — Vulkan now uses a zero extent. Needs the test that pins it.
- `cmdSetPolygonFillMode` worked on OpenGL and was an empty override on Vulkan, where fill is baked
  into the PSO — so the editor's wireframe toggle, its only caller, silently rendered solid geometry
  on Vulkan. Removed from the interface and both backends; `GeometryPass` now keys its pipeline cache
  by fill mode and binds a second, `Line`-baked pipeline instead. That also retired an OpenGL-only
  ordering trap: `glPolygonMode` was applied from inside `cmdBindPipeline`, so `GeometryPass`'s call
  before the first bind had never done anything.
- `PrimitiveTopology::LineLoop` mapped to `GL_LINE_LOOP` on OpenGL and to
  `VK_PRIMITIVE_TOPOLOGY_LINE_STRIP` on Vulkan, which has no loop topology — so the closing segment
  existed on one backend only. Nothing created a pipeline with it (`DebugPass` draws every line batch
  through one `Lines` pipeline and ignores `LineData::renderType`), so no rendering was actually
  wrong, contrary to the first read of this. Replaced with `LineStrip`, which both backends have;
  closing a loop is now the caller's job.
- The suite was intermittently failing: Vulkan's device creation faulted a couple of dozen tests into
  a run, and the failures landed on whichever tests happened to run last, so they read as leaks in
  unrelated code. Cause was the fixture calling `glfwInit`/`glfwTerminate` around *every* test —
  terminating unloads the Vulkan loader the next instance is about to use. GLFW now comes up once per
  process through a `::testing::Environment`. Three consecutive full runs green afterwards.
- Handles carry no generation counter (`PipelineHandle` is a bare `uint32_t id`), and both backends
  recycle ids through a free list, so a handle held across a destroy is byte-identical to the next
  resource created in that slot. A caller keeping a stale handle does not get a detectable error; it
  silently addresses someone else's pipeline. Worth deciding whether that is acceptable or whether
  handles should carry a generation.
- Drawing with a genuinely dead pipeline handle diverges: OpenGL's `cmdBindPipeline` finds no live
  resource and returns early, leaving the previously bound program current, so the draw quietly
  succeeds with the wrong pipeline; Vulkan faults. Invalid API use either way, but not equally loud.
- Neither backend defers freeing a pipeline: `destroyGraphicsPipeline` calls straight through to
  `glDeleteProgram` / `vkDestroyPipeline`, with no deletion queue and no fence wait, so on Vulkan the
  caller must have waited. `ImGuiRHI.cpp:113` (font-atlas rebuild) and `TextRenderer.h:417` both
  destroy a pipeline outside init and neither calls `waitIdle` — confirmed absent in both files.
  Whether either is reachable while a frame is in flight is unverified; if it is, it is a real
  Vulkan crash.
- Descriptor *set* indices exist on Vulkan and nowhere on OpenGL. `OpenGLRHI::cmdBindDescriptorSets`
  (`src/renderModule/OpenGLRHI.cpp:1588`) names neither the set index nor `firstSet`: it flattens
  every bound set's bindings into one list and binds by binding number alone. Two sets that each use
  `binding = 0` work on Vulkan and collide on OpenGL, last bind winning, silently. Measured, with a
  distinct colour in each set and a shader reading two channels from each: Vulkan
  `(24, 72, 136, 200)`, OpenGL `(136, 200, 136, 200)` — the second set's buffer answered both reads,
  with no error from either the GL driver or the shader compiler. The loss happens twice over: the
  RHI's second `glBindBufferBase` overwrites the first, and `SFE_SET` collapses both shader blocks to
  `layout(binding = 0)`, which GLSL accepts. Sets with distinct binding numbers, and a single set
  bound at `firstSet = 1`, both work on both backends and are pinned by
  `TwoDescriptorSetsBoundAtOnceEachReachItsOwnBinding`. The fork: give OpenGL a per-set binding
  stride, or state that set indices are Vulkan-only and binding numbers must be unique across every
  set a pipeline binds. Until then the second is what the code does and what callers must assume.
- A wrong `firstSet` is invisible in the attachment on both backends. Binding the set at `0` instead
  of `1` for `rhi_test_set_one.fs` leaves OpenGL unchanged, since it never reads the offset, and on
  Vulkan the validation layer rejects the frame (`VUID-vkCmdDraw-None-08600`, "statically uses
  descriptor set 1 ... the set (1) is out of bounds for the number of sets bound (1)") while the draw
  still produces the correct pixels — reading an unbound set is undefined and this driver's undefined
  answer happened to be right. So `firstSet` is a parameter the suite can only check through the
  validation log, which is another instance of "a frame that trips validation can still pass gtest".
- Binding 15 is reserved on OpenGL only: `sfe.glsl` expands `SFE_PUSH_BLOCK` to
  `layout(std140, binding = 15)` and the backend binds its push-constant UBO there. A descriptor at
  binding 15 in a pipeline that also uses push constants is fine on Vulkan and overwritten on OpenGL.
- One RHI descriptor set can become two Vulkan sets and shift every later set index.
  `descriptorLayoutNeedsSplit` (`VulkanRHIVkUtil.h:266`) splits a layout when an image and a buffer
  descriptor share a binding number, `expandSetLayouts` pushes both, so an RHI set 0 occupies Vulkan
  sets 0 and 1 and an RHI set 1 lands at Vulkan set 2 — while OpenGL is unaffected, having no set
  index. A shader written with `SFE_SET(1, ...)` against such a pipeline is right on OpenGL and wrong
  on Vulkan, and nothing in `DescriptorSetLayoutDesc` says the layout will split.
- `VulkanRHI::cmdBindDescriptorSets` returns early, abandoning the sets already collected, when any
  handle in the array is dead; OpenGL skips the dead one and binds the rest.
- Three `AddressMode` values are unexercised and one of them is under-specified: `SamplerDesc` has no
  border colour, so `ClampToBorder` clamps to whatever each backend happens to default to.
- `updateDescriptorSets` has no documented synchronisation contract, and the two backends answer
  "does a rewrite affect an already-recorded draw?" differently: OpenGL copies the set's bindings into
  the recorded command at record time, Vulkan records only the `VkDescriptorSet` handle. Today a
  single scene fence means the question never bites, but nothing in the interface says the caller must
  have waited, and that must be revisited if frames-in-flight are added.
- A descriptor write whose type disagreed with the layout was the worst kind of split: OpenGL matched
  its slot on binding **and** type, so the mismatched write appended a second slot, the original stayed
  authoritative, and the rewrite was silently invisible; Vulkan passed the caller's type to the driver,
  which read `pImageInfo` where the layout promised a buffer and took an access violation. A caller
  developing against OpenGL would have shipped a Vulkan crash. Fixed — both backends now take the type
  from the set's layout, which is the only thing that can define it, and reject a disagreeing write with
  a named error instead. `WriteDescriptor::type` is now advisory; removing the field would make the
  mistake unexpressible rather than merely detectable, at the cost of 39 call sites.
- `AddressMode::ClampToBorder` diverges and cannot be fixed in a backend: OpenGL returns
  RGBA(0, 0, 0, 0) (it never sets `GL_TEXTURE_BORDER_COLOR` — the call is commented out around
  `OpenGLRHI.cpp:2586`), Vulkan returns RGBA(0, 0, 0, 255) (`VulkanRHIResources.cpp:855` hard-codes
  `VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK`). `SamplerDesc` has no border colour, so neither value is
  anything a caller asked for. Needs a border-colour field before it can be pinned.
- `AddressMode::MirrorClampToEdge` was used without enabling `samplerMirrorClampToEdge`, a validation
  violation on a Vulkan 1.2 instance (`VUID-VkSamplerCreateInfo-addressModeU-01079`) that this driver
  happened to honour. Fixed — device creation now queries and enables `VkPhysicalDeviceVulkan12Features`
  (which also carries `hostQueryReset`, so the separate promoted struct it used to chain was replaced;
  chaining both the aggregate and a struct it promotes is itself illegal).
- Array descriptors (`DescriptorSetLayoutBinding::count > 1`) were accepted by the interface and
  delivered by neither backend: OpenGL bound only `images[0]`, so `tex[1]` sampled an unbound unit and
  came back black, silently; Vulkan declared the array in the layout but wrote `descriptorCount = 1`
  from `images.front()`, so element 1 was never written and the first draw reading it **lost the
  device** — silently through the interface, which reported success and handed back zeros. Both fixed:
  OpenGL loops over the elements using `binding + i` as the unit or buffer point, Vulkan writes the
  whole array in one `VkWriteDescriptorSet` over a contiguous info span. That also removed a latent
  dangling pointer on the Vulkan side, which took `&infos.back()` while the vector could still grow.
  `WriteDescriptor::arrayElement` (since 12-06) writes from any element, the others kept, and a write past the
  array's end is refused aloud on every backend (`DescriptorWriteFromAnArrayElementReplacesOnlyItsOwn`).
- Rewriting a descriptor set that is bound into a *recording* command buffer is invalid on Vulkan
  (the command buffer is invalidated unless the set is UPDATE_AFTER_BIND, which this RHI never uses)
  and harmless on OpenGL, which snapshots the bindings at record time. A test was doing it and passing;
  validation rejected the frame it recorded. The case has been removed rather than pinned. The
  interface documents none of this — a caller must rewrite between frames.
- The suite used to fail intermittently on Vulkan — roughly two runs in ten, landing on whichever tests
  ran late, which made them read as bugs in unrelated code. Two causes were found and fixed: the fixture
  cycled `glfwInit`/`glfwTerminate` around every test, and `terminate` unloads the Vulkan loader the next
  instance is about to use (GLFW now comes up once per process); and `VulkanRHI::cleanup` swept
  framebuffers without freeing their `ownedViews`, leaking an image view per pinned attachment layer on
  every one of the ~40 device teardowns a run performs (`destroyFramebuffer` already freed them; the
  shutdown sweep did not). 32 consecutive full runs are now clean with zero validation output. That is
  evidence, not proof: it would still be consistent with a residual failure rate of a few percent.
- `mapBuffer` could not read a buffer on either backend, and the two `CpuAccess` values that worked
  were exact opposites. OpenGL returned a pointer for `None`/`Read` and null for `Write`/`ReadWrite`;
  Vulkan the reverse. `OpenGLRHI::toGLMapFlags` ORed in `GL_MAP_INVALIDATE_RANGE_BIT |
  GL_MAP_UNSYNCHRONIZED_BIT` from the buffer's `cpuAccess` alone, and either is an error alongside
  `GL_MAP_READ_BIT`, so `glMapBufferRange` failed; `VulkanRHI::createBuffer` treated only
  `Write`/`ReadWrite` as host-mapped and put `Read` in device-local memory `vmaMapMemory` cannot reach
  — so the one enumerator that names a GPU-to-CPU transfer was the one Vulkan could not map. Both
  fixed: the OpenGL flags now key off the *map mode* (invalidate/unsynchronized only for a write-only
  mapping, never one that reads), and Vulkan treats any `cpuAccess` other than `None` as host-mapped.
  This was also why `BufferInitialDataAndUpdateAreVisibleThroughMap` skipped on OpenGL from the suite's
  first run; that skip is now gone and the suite has no skips left.
- The engine's only two-set bind (`LightingPass.cpp:435`) is safe, but by an unstated invariant. Set 0
  holds only samplers (bindings 0,1,2,3,5,6,7,8,12,13,14) and set 1 only uniform buffers
  (3,5,9,10,11,15). Numbers 3 and 5 appear in both, and that is harmless on OpenGL *only* because
  texture units and uniform-buffer points are separate namespaces there. The real OpenGL rule is that
  binding numbers must be unique per namespace across every set a pipeline binds; two sets that both
  put a buffer at binding 0 collide silently, last bind winning. Nothing checks this.
- **The Vulkan backend does not reproduce its own frame.** `compare-backends.ps1 -SelfTest` renders the
  same backend twice and diffs the two captures. OpenGL: 0 differing pixels, exactly reproducible.
  Vulkan: 342 and 457 differing pixels across two attempts, max channel delta ~240. So a Vulkan capture
  carries ~400 pixels of run-to-run noise, which is also what makes the cross-backend number wobble
  (312 048 / 311 799 / 311 792 on one unchanged build). Consequences: any backend comparison finer than
  that noise floor is meaningless, and the frame diff cannot serve as a regression check for a change
  whose effect is smaller. Cause unknown — a race, an uninitialised read, or a frame-timing dependency
  are all consistent with it. `-SelfTest` now takes `-SelfTestBackend opengl|vulkan`; it only ever
  checked OpenGL before, which is why this went unnoticed.
- The descriptor-layout split is gone. It answered a repeated binding number by splitting the layout
  into two Vulkan sets, images in one and buffers in the other, which silently shifted the set index of
  every layout after it. Nothing used it: all 128 `SFE_SET` declarations and every layout in the engine
  keep their binding numbers distinct. `createDescriptorSetLayout` now rejects a duplicate binding
  number with a logged error instead of reinterpreting it. That also frees `WriteDescriptor::type`,
  which only existed to disambiguate the two halves of a split layout.
- `WriteDescriptor::type` is gone. It duplicated a fact the layout already fixed, and the only thing a
  caller could do with the second copy was contradict the first — silently ignored on OpenGL, an access
  violation on Vulkan. With the split removed, one binding number names exactly one descriptor, so both
  backends read the type from the set's layout. 67 assignments across 14 files went with it; nothing
  else changed shape. Verified by more than the suite: OpenGL renders its comparison frame bit-identically
  before and after (0 of 2 073 600 pixels differ), which is a real check because OpenGL is
  self-deterministic. No equivalent check exists for Vulkan until its own nondeterminism is fixed.

- `updateTexture` cannot address a mip level of a 2D texture. It hardcodes level 0 on both backends
  (`OpenGLRHI.cpp:2298`, `VulkanRHIResources.cpp:769`); the only mip-addressed writes in the whole
  interface are `updateCubeFace` / `updateCubeMip`, which are cube-only. So the contents of a 2D
  texture's lower levels can only ever be whatever `createTexture` generated. Either `updateTexture`
  gains a mip parameter or the interface says the chain is generated and not writable.
- `updateTexture` on an already-mipped 2D texture diverges, and nothing catches it today. Vulkan
  regenerates the whole chain on every call (`VulkanRHIResources.cpp:775-777`); OpenGL writes level 0
  and never regenerates (`OpenGLRHI.cpp:2296-2303`). After `createTexture(data)` + `updateTexture`,
  a sample at lod 1 sees the new data on Vulkan and the original data on OpenGL. Read from the
  source; the mip test deliberately avoids the combination, so no test fails yet.
- `FramebufferAttachmentDesc::mipLevel` is dropped by Vulkan for a `Tex2D`. `viewFor`
  (`VulkanRHIPipelines.cpp:767-768`) returns the texture's whole-chain view whenever
  `att.layer == UINT32_MAX || dimension == Tex2D`, ignoring `mipLevel`, while OpenGL passes it to
  `glFramebufferTexture2D` (`OpenGLRHI.cpp:2174`). Rendering into a specific mip of a 2D texture
  works on OpenGL and silently targets the base level on Vulkan.
- `SamplerDesc` has no mip-filter field. The mip mode is derived from `minFilter` alone, so only
  `LinearMipmapLinear` opens the chain: anything else leaves Vulkan's `maxLod` at 0
  (`VulkanRHIResources.cpp:849-851`) and OpenGL on a non-mipmap `GL_TEXTURE_MIN_FILTER`. Both
  backends agree — with `Nearest`, every lod returns level 0 — so this is a gap in what the
  interface can express, not a divergence. It does mean nearest-within-a-level plus
  nearest-between-levels is not requestable.
- `VulkanRHI::readbackTexture` used a dangling pointer. It cached
  `source = getLive(m_textures, handle.id)`, then created the scratch RGBA8 image through
  `createTexture`, which push_backs into `m_textures` and reallocates it, and then blitted from
  `*source`. Only reachable for a non-depth, non-RGBA8 texture, which nothing exercised until the
  format matrix did — it crashed ~10% of Vulkan runs, sometimes splashing onto whichever tests ran
  after it. This is the residual flakiness the suite has been carrying. Fixed: `source` is re-fetched
  after the scratch is created, next to the existing `tex` re-fetch.
- `VulkanRHI::publishDisplay` had the same bug on the editor's live path: `srcTex` was fetched, then
  `ensureDisplayTextures` created the two display textures, then `*srcTex` was blitted. It fires
  whenever the display textures are created — the first publish and every viewport resize. Found by
  reading, not by a test; no headless test reaches `publishDisplay`. Fixed the same way.
- `DEPTH_COMPONENT32` cannot be created with initial data on either backend, for two independent
  reasons. Vulkan's upload goes through `copyBufferToImage`, which hardcodes
  `aspectMask = VK_IMAGE_ASPECT_COLOR_BIT` (`VulkanRHIResources.cpp:608`) and cannot address a depth
  image; and the backends disagree what the bytes would mean anyway — OpenGL takes `GL_UNSIGNED_INT`
  into a 32-bit unorm (`OpenGLRHI.cpp:295`), Vulkan maps the format to `VK_FORMAT_D32_SFLOAT`
  (`VulkanRHIVkUtil.h:23`). One byte buffer cannot serve both.
- `TextureDimension::Tex3D` is an enumerator only one backend implements. OpenGL creates one through
  `glTexImage3D` (`OpenGLRHI.cpp:2486-2495`); Vulkan rejects the dimension outright and returns a null
  handle (`VulkanRHIResources.cpp:713-716`), and `createImage` could not serve one anyway —
  `imageType` is hardcoded to `VK_IMAGE_TYPE_2D` (`:638`) and the view type is picked from Cube /
  Array / 2D only (`:624-632`). The caller gets a null handle and no other signal. This is the
  suite's one legitimate skip.
- `updateTexture` cannot write a volume on either backend, and the signature has no z or depth
  parameter to carry one. OpenGL routes it to `glTexSubImage2D` against `GL_TEXTURE_3D`
  (`OpenGLRHI.cpp:2296-2303`), which is a silent GL error rather than a partial write; Vulkan pins
  `layerCount = 1`, `imageExtent.depth = 1` at `z = 0` (`VulkanRHIResources.cpp:770-773`). So
  `createTexture`'s initial data is the only way a volume's contents can ever be set.
- `readbackTexture`'s `layer` does not reach a 3D texture's depth. `OpenGLRHI.cpp:990` rejects any
  dimension that is not `Tex2D` or `Array` before the layer path at `:1006`, which is gated on
  `isArray` alone. Slices have to be read by sampling a `sampler3D` instead. (Since fixed: `layer` is a volume's
  depth on both backends, Vulkan's copy at that z of the image's one layer; see the divergences fixed below.)
- `AttachmentStoreOp` never reaches the OpenGL backend. `createRenderPass` copies the whole
  `RenderPassDesc` into `GLRenderPass::desc` (`OpenGLRHI.cpp:839-850`) and the field is never read
  again; there is no `glInvalidateFramebuffer` anywhere in the backend, so `Store` and `DontCare` are
  one code path. Vulkan does honour it (`VulkanRHIPipelines.cpp:900` colour, `:922` depth,
  `toVkStoreOp` at `VulkanRHIVkUtil.h:282-284`), and this driver simply keeps the pixels. The two
  agree today by coincidence: the moment a driver or a future GL invalidate path actually discards,
  they stop agreeing, and no test on GL could tell the two ops apart.
- The suite's long-standing Vulkan flakiness (`SEH 0xc0000005` in `SetUp()`, landing on whichever
  tests happened to run next) was the fixture leaving the OpenGL context current on a window it then
  destroyed. The next Vulkan test created its device on a thread still carrying the GL driver's
  thread state. Measured: interleaved OpenGL/Vulkan failed 5 runs in 10, Vulkan-only passed 3 in 3
  (48 tests), and one Vulkan test repeated 40 times in-process never failed — so it was never
  repeated init/cleanup, always the alternation. Fixed by `glfwMakeContextCurrent(nullptr)` before
  the window is destroyed: 0 failures in 10. Note the rate is driver-dependent — the same binary ran
  20 clean runs a week earlier and 5-in-10 failures after, so a clean batch alone never proved
  anything here.
- `overrideClearColors` has no length and no per-entry fallback. Both backends read element `i` for
  every `i < colorAttachmentCount` (`OpenGLRHI.cpp:1359-1363` copies that many at record time,
  `VulkanRHIPipelines.cpp:1346` indexes the same range), so the `size >= colorAttachmentCount` note at
  `RenderHardwareInterface.h:350` is load-bearing, not advisory: a caller who sizes the array to the
  attachments they actually meant to override silently overreads their own buffer on both backends.
  There is no way to override one attachment and leave the others at their baked clears.
- `vkCmdPushConstants` is called with `VK_SHADER_STAGE_FRAGMENT_BIT` against a pipeline layout that
  has no fragment push-constant range (VUID-vkCmdPushConstants-offset-01795), and a pipeline is
  created whose fragment shader writes location 0 with no colour attachment bound. Both show up in
  `engine/bin/sfe_fatal.log` on every suite run. Neither fails a test today; both are validation
  errors the suite should not be producing.
- `getBackbufferFramebuffer` returns opposite things to the same headless host. OpenGL returns an
  *invalid* handle unconditionally (`OpenGLRHI.cpp:1721-1724`), where null is not an error value —
  `execBeginRenderPass` reads it as "bind FBO 0" (`:1404-1413`) and `execBlit` resolves it to GL
  framebuffer 0 (`:2714-2733`). Vulkan returns a *valid* handle (`VulkanRHIPipelines.cpp:1028-1030`),
  created in `init()` regardless of `presentToScreen()`, carrying `swapchainTarget = true` and no
  `VkFramebuffer`. So `if (rhi.getBackbufferFramebuffer())` answers differently on the two backends
  for the identical host.
- Drawing into the backbuffer faults on Vulkan. `cmdBeginRenderPass` rejects a swapchain-target
  framebuffer *silently* (`VulkanRHIPipelines.cpp:1317-1319`), so a following `cmdBindPipeline` +
  `cmdDraw` is recorded outside any render pass instance, and `cmdDraw` has no guard
  (`VulkanRHIPipelines.cpp:1519-1523`). Measured: `SEH 0xC0000005`, not a validation message. OpenGL
  draws into the window's default framebuffer instead. Reproduced deterministically with a probe,
  which is deliberately not kept in the suite. Needs a decision: guard and log, or make the silent
  reject an error the caller can see.
- On Vulkan a blit into the backbuffer is a latch, not a copy: it stores the source as the present
  source (`VulkanRHIPipelines.cpp:1582`), so every later `present()` takes the present-blit path. It
  survives the source being destroyed (`recordPresentBlit` falls back on a dead handle, `:606-622`),
  but the handle is never cleared, so a recycled texture id could be presented by accident.
- `framesInFlight()` is 1 on OpenGL and 2 on Vulkan. OpenGL never overrides it and takes the interface
  default (`RenderHardwareInterface.h:496`); Vulkan returns `kMaxFramesInFlight` (`VulkanRHI.h:129`,
  `:348`). Anything a pass sizes by it gets half as many slots on OpenGL. Not a bug by itself, but it
  means per-frame aliasing is only ever exercised on Vulkan.
- Vulkan's `drawFrame` can return early at `VulkanRHI.cpp:1172`, before the
  `m_currentFrame = (m_currentFrame + 1) % kMaxFramesInFlight` at `:1259`. If that path is hit the
  frame index does not advance, and the next frame reuses the previous frame's per-frame resources.
  Read from the source; no test reaches that branch.
- `submit(lists, count)` was a lie on Vulkan: it used `lists[0]` only, and every `beginCommandList` of a
  frame reset the same `m_sceneCmds[m_currentFrame]`, so only the last recording survived — and a
  second `beginCommandList` right after a `submit` reset a buffer the GPU might still be executing.
  Every engine caller already submitted one list at a time. Fixed: `submit(CommandListHandle)` takes one
  list; beginning a list while another is unsubmitted logs an error on both backends; Vulkan's
  `beginCommandList` first waits for the pending scene through `finishPendingScene()`, which is now the
  one place that waits, recycles and resets — `drawFrame` and `publishDisplay` call it too, and
  `publishDisplay` no longer leaks the pending list's slot.
- Vulkan draws outside a render pass faulted (`SEH 0xC0000005`), e.g. after `cmdBeginRenderPass` silently
  rejected the backbuffer. Fixed: that rejection now logs, and `cmdDraw` / `cmdDrawIndexed` /
  `cmdDrawIndirect` / `cmdDrawIndexedIndirect` without an active pass log and are dropped. A real
  240-frame runtime capture produces none of these errors.
- Cross-backend frame diff moved from ~311 800 differing pixels to 319 032 (frame 240). Vulkan's own
  frame-to-frame noise is ~400, so this is a real change, but it is not attributed: the GPU driver
  changed in the same week, and there is no stored reference image from before.
- `cmdUpdateBuffer` applied at different moments. OpenGL recorded it and replayed it in list order at
  `submit`; Vulkan wrote host-mapped buffers at the call, recorded `vkCmdUpdateBuffer` for small
  device-local ones, queued large ones for the next list, and silently dropped device-local updates
  inside a render pass. `DebugPass` wrote each chunk of debug geometry to offset 0 of one buffer
  between draws, so on Vulkan every draw read the last chunk. Fixed by one contract on both backends:
  the write happens at the call. OpenGL writes immediately (the recorded command is gone); Vulkan
  copies device-local buffers through a staging buffer at once (`copyThroughStaging`, shared with
  `updateBuffer`). `DebugPass` writes each group to its own offset, draws with `firstVertex`, and
  grows its buffers to the frame's total.
- The runtime frame on Vulkan records draws into a command buffer that validation reports as
  invalidated: "VkDescriptorSet was destroyed or updated without UPDATE_AFTER_BIND". Some pass updates
  a descriptor set after binding it in the same list. OpenGL has no such restriction. 13 messages per
  240-frame capture, identical before and after the `cmdUpdateBuffer` change. Not yet traced to a pass;
  it may account for part of the cross-backend frame diff.
- `cmdPipelineBarrier` does nothing observable on either backend. Vulkan records a `vkCmdPipelineBarrier`
  with only a `VkMemoryBarrier` and never touches image layouts (`VulkanRHIResources.cpp:1223-1240`);
  `cmdEndRenderPass` already moves attachments to `SHADER_READ_ONLY`. OpenGL replays it as
  `glMemoryBarrier` built from `dstAccess` alone (`OpenGLRHI.cpp:2799-2806`, `:2754-2789`), dropping
  `srcStage`, `dstStage` and `srcAccess`. Callers cannot rely on those three fields.
- Vulkan validation reports timestamp queries used without a reset (8 per suite run). `beginCommandList`
  writes its timestamp to `m_currentFrame * kTimestampsPerFrame`, so a second list in the same frame
  reuses the slot. Likely introduced by the suite now submitting several lists per frame; not traced.
- `lastGpuMs` stayed 0 on a device that cannot time (Vulkan without a usable timestamp period or bits made no
  timestamp pool), with no signal to the caller, and the backends timed different things: OpenGL the previous submit,
  Vulkan the frame `framesInFlight()` ago. Fixed (12-06), one rule: from the start of a frame's first list to the end of
  its last, `present()` closing the frame, read once the GPU is past it and never waited for (OpenGL keeps a ring of
  eight frames' timestamps); `timesGpu()` says whether the device can time at all, and where it cannot the render
  system's `gpuTimed` is false, the profiler writes "GPU not timed" and null times, the overlays "gpu not timed"
  (`LastGpuMsIsZeroBeforeAnyFrameAndPositiveAfterRealWork`, `Profiled.AFrameTheDeviceCouldNotTimeHasNoGpuTime`).
- The capability flags are dead. `supportsFullPipeline`, `supportsGpuResources`, `supportsGeometryPass`
  and `supportsRenderPass` are true on both backends, so every reduced-pipeline path never runs:
  `RenderSystem.cpp:250-287` and `:682-735`, Vulkan's named-pass list at `VulkanRHIPipelines.cpp:193+`,
  the checks in `TextOverlayPass.cpp:20`, `:36`, `Engine.cpp:54` and `ChunksSystem.cpp:70`. Comments at
  `TextOverlayPass.cpp:18` and `SystemsPriority.h:32` still describe Vulkan as a reduced pipeline.
  `supportsRenderPass(nullptr)` is true on OpenGL and false on Vulkan; nothing passes null. The
  capability test keeps its own copy of the 19 `RENDER_PASSES` names because `SystemsPriority.h` does
  not compile in the test target. Candidate for removal, together with that test.
- `ShaderModuleDesc` means different things per backend. OpenGL compiles `source` as include-expanded GLSL
  and ignores `name` (`OpenGLRHI.cpp:2343`); Vulkan ignores `source` and loads
  `shaders/vulkan/<name>.spv` (`VulkanRHIPipelines.cpp:854-863`). The field comment promising "GLSL/HLSL
  text or SPIR-V bytes" (`RenderHardwareInterface.h:252`) matches neither.
- Vulkan caches shader modules by name (`VulkanRHIPipelines.cpp:858-871`) and `destroyShaderModule` never
  clears the cache (`:875-882`). Two creates with the same name share one handle, so destroying one
  destroys the other; after a destroy and slot reuse, creating the old name returns a different shader.
  OpenGL creates a separate shader each time. Read from the source, not pinned by a test.
- Vulkan leaked every texture and buffer slot. `destroyTextureInternal` and `destroyBufferInternal` reset
  the resource, `live` included, and `recycleResource` then saw a dead slot and returned without adding
  the id to the free list (`VulkanRHI.h:219`). Destroy id 3, create again, get id 4 — forever. Fixed by
  no longer resetting in the `*Internal` functions; `recycleResource` resets the slot itself. Pinned in
  `TextureHandleSurvivesDestroyAndRecreate` for textures and buffers. Consequence: stale handles can now
  alias a new resource on Vulkan too, as they always could on OpenGL — see the generation-counter note.
- OpenGL `capturePublishedFrame` read the *other* display slot first and streamed through two PBOs, so
  it handed back the frame from one publish earlier, returned false on the first call after a resize,
  and right after the slots were created or resized read a slot nothing had been written to (garbage in
  the editor viewport after a resize). Vulkan copied the published slot synchronously. Fixed: OpenGL now
  blits the published slot and reads it with a synchronous `glReadPixels`, like Vulkan; the PBO ping-pong
  is gone.
- Remaining capture differences: OpenGL downscales the stream to at most 1280 wide
  (`ensureStreamCaptureResources`), Vulkan returns the full display size. `publishDisplay({})` after a
  publish re-publishes the last frame on Vulkan (its present source is the display texture) and does
  nothing on OpenGL. Vulkan's `publishDisplay` also changes the present blit source as a side effect.
- Removed the four dead capability flags (`supportsFullPipeline`, `supportsGpuResources`,
  `supportsGeometryPass`, `supportsRenderPass`) with the reduced-pipeline paths in `RenderSystem`,
  `Engine`, `ChunksSystem` and `TextOverlayPass`, and the flags test. Runtime capture after removal:
  319 490 differing pixels, same validation profile as before.
- Every Vulkan frame recorded into an invalidated command buffer. `CascadedShadowPass`, `PointLightPass`
  and `GlassPass` rewrite binding 4 of their set per draw to swap the diffuse/mask texture while that
  set is bound in the list being recorded (714 rewrites per 240-frame capture; validation showed only
  13 messages because it hit its duplicate limit). OpenGL was fine: it captures a set's contents when
  the bind is recorded. Fixed in the Vulkan backend, not the passes: each list remembers the
  `VkDescriptorSet`s it bound, and `updateDescriptorSets` on a set bound in an open, pending or in-flight
  list gives the handle a fresh copy (`detachBoundSet`, `VkCopyDescriptorSet` of every binding) and
  writes that. Replaced sets are freed at the next `beginFrame` of the same slot. Same contract on both
  backends now: a bind captures the set.
- The present blit used one `m_blitDescriptorSet` for both frame slots and rewrote it every present while
  the other slot's present could still be pending (VUID-vkUpdateDescriptorSets-None-03047, intermittent;
  one run showed a 10k-pixel jump in the cross-backend diff). Fixed: one blit set per slot.
- Vulkan timestamps: fixed. The first list of a frame writes the start, every list writes the end and
  resets that single query first if it was already written this frame.
- Vulkan shader module cache: fixed with a reference count per shared module. Every create adds one,
  every destroy drops one, the module and its cache entry go at zero.
- Still in the runtime capture: one `vkQueueSubmit` image-layout expectation (SHADER_READ_ONLY expected,
  COLOR_ATTACHMENT found), and `vkCreateGraphicsPipelines` vertex attributes not consumed by the vertex
  shader. Not investigated.
- The suite's own validation errors are gone: the MRT test pipeline declared push constants for `Vertex`
  only while the shared draw helper pushed `Vertex | Fragment` (engine passes all match their
  declarations), and the clip-space depth test drew a colour-writing shader into a depth-only pass (now
  `rhi_test_depth_only.fs`). A suite run now logs only the deliberate negative-test messages.
- A sampled texture sampled before anything rendered into it was in the wrong layout on Vulkan. Textures
  created without data and with `ColorAttachment` usage started in `COLOR_ATTACHMENT_OPTIMAL`, but every
  render pass leaves its attachments in `SHADER_READ_ONLY`. `TAAPass` samples its second history
  texture on its first frame, before it was ever a target (VUID-vkCmdDraw-None-09600, once per start and
  again after each resize, when TAA recreates its textures). Fixed: a `Sampled` texture starts in
  `SHADER_READ_ONLY`. A runtime capture now has no FATAL validation message.
- Also open, harmless: `vkCreateGraphicsPipelines` warns that some engine vertex layouts declare
  attributes the vertex shader does not read.
- `compare-backends.ps1` now compares every intermediate stage, strictly: a stage is identical only with
  zero pixels past `-Threshold` (default 0). The old "noise" class (mean delta under 1) passed a final
  image with 11% of its pixels different.
- Capture determinism. There is no random number generator in the engine or scene setup (tints, phases
  and material keys are hashes of ids and positions), so run-to-run variation is timing. Two sources
  fixed for captures: render-pool tasks (per-pass culling) now run on the calling thread
  (`ThreadPool::setRenderTasksInline`), which removed a close caster's shadow vanishing between runs
  (OpenGL self-test went from 96% differing to 0 on one run); and the runtime waits for every worker pool
  to drain before each captured frame (`ThreadPool::waitIdle`). Measured afterwards: an OpenGL
  self-test has every stage identical, but its ordinary (non-dumping) final capture still differed by
  5 576 pixels on a second run; a Vulkan self-test differs in shadow cascades 1-2, where a whole caster
  is present in one run and absent in the other, plus 1-step TAA rounding. The pools are already idle at
  every frame start (measured), so what remains is parallel work inside a frame or GPU-side. Closed (12-06): not the
  RHI. Two fresh games, the same view on Vulkan: 5 pixels of 2 073 600 differ on arrival, 0 thirty seconds later;
  what differs between runs is what is still being streamed in when the shot is taken, not how a frame is drawn.

## RHI code review, backend against backend

Read-only review of both backends by area. Ordered by effect on the engine's current frame. The depth
range claim from the review ("Vulkan stores z_ndc unconverted") is wrong: the convention tests pin
identical depth on both backends (Vulkan uses depth-clip-control with [-1,1]).

Every item it found is fixed, each in the list below: the sampler units and uniform blocks OpenGL rebound by name,
seamless cube filtering, the depth formats' precision, `GL_DITHER` and the sampler left bound where none is given. Two
it listed went with the code they were in: Vulkan running an old `.spv` (shaders are compiled from their text on every
backend) and OpenGL's `capturePublishedFrame`.

## RHI divergences fixed from the review, each pinned by a test

- OpenGL sampler unit overridden by GLSL name after link (`DescriptorSamplerUnitFollowsBindingNotName`):
  table removed, `layout(binding)` decides the unit as on Vulkan. SSAO blur diff 8.6% -> 0.07%.
- OpenGL seamless cube filtering (`CubeLinearSampleAtAFaceEdgeBlendsTheAdjacentFace`): enabled at init.
- A texture written with no sampler (`ATextureWrittenWithNoSamplerIsReadLinearClampedOverEveryLevel`): OpenGL left the
  unit's last sampler bound and Vulkan wrote a null one; every backend now reads it linear between texels and levels,
  clamped to the edge (OpenGL an integer texture by its nearest texel, which no device filters).
- `GL_DITHER`, on by default in OpenGL alone: off at init.
- A write asked off the device's thread was copied twice, into a vector by the asking thread and again by the device's
  thread (Vulkan, D3D11, D3D12): now once, by the asking thread, into upload memory (`UploadArena`; D3D11 a staging
  resource), the device's thread recording only the GPU's copy (`WritesFromManyThreadsAtOnceLandAsAsked`). D3D11's
  buffer that is only uniform keeps its posted copy: its bytes live on the CPU, in what a map hands out.
- The game under every validation layer on all four backends (start, lake shore, stream, bog), 12-06: Vulkan reset its
  frame's end timestamp from the host while a list sent before (the frame's present, a shot's list after it) could still
  write it (VUID-vkResetQueryPool-firstQuery-02741): reset in the list now. Then the slot's reset from the host at its
  wait tripped the same check (the layer refuses a host reset while any list naming the pool may run, the other slot's
  too): no query is reset from the host now, a slot's timestamps, marks and pass counts are reset in its first list after
  its wait (`m_queriesToReset`), and the device's host query reset is no longer asked for. Vulkan was given vertex
  attributes its shader does not read (a warning): left out by the shader's inputs now. One warning stays, legal by the
  layer's own words: the grass's shadow pipeline shares grass_clump.vs, whose shade its fragment shader does not read.
  OpenGL's driver output was never on (the call commented out): on with STELFORGE_VALIDATION; no error. Its speed advice
  is a warning now, not an error: storage and indirect buffers the CPU never touches were hinted STATIC_DRAW and the
  driver moved them (~150 notes a run): DYNAMIC_COPY now. The ~790 notes a run "pixel transfer is synchronized with 3D
  rendering" were not texture writes, as first thought (the single-copy rule below left them as they were, 916 a run):
  each came with "buffer copied/moved from VIDEO memory to HOST memory" for a buffer the CPU reads back, one pair a
  frame for each (the grass's counts, the particles' catch). OpenGL made such a buffer by glBufferData with a
  DYNAMIC_READ hint, so it lived in video memory while the GPU wrote it and each map moved it to the host's in step
  with drawing, the frame the only one in flight. Fixed: OpenGL keeps two frames in flight with a fence each, as every
  other backend (`beginFrame` waits for its slot, a hidden window paced by it too), and a buffer read back
  (`CpuAccess::Read`/`ReadWrite`) lives in the host's memory, mapped for good (`AReadBackBufferHoldsWhatItsFrameWroteWhenItsSlotComesRound`).
  The "pixel transfer is synchronized" notes stayed (917 a run) and were then traced to their cause: two `cmdBlit`s for
  each note, every second of a run (the water's, the glass's and the particles' copy of the picture, each frame); a
  copy of what the frame drew, in order with drawing, as on every backend: the driver's advice, not a fault. A vertex
  or index buffer the CPU never maps was hinted STATIC_DRAW while copies from upload memory fill it (24 notes): every
  such buffer is COPY now (STATIC, DYNAMIC where a shader writes it). Left (12-06, a run under validation): ~90 notes
  "copied/moved from VIDEO memory to HOST memory" for buffers the CPU maps to write (`CpuAccess::Write`), at the load and
  after a teleport, and one vertex shader the driver compiles again for a state. D3D11 and D3D12: nothing.
- D3D11's FXC refused the ground's first round (X3662: a UAV atomic, then gradients after it in the same shader model 5.0
  pixel shader), so GeometryPass drew the ground in one round there. The rounds no longer count by atomics: each pixel
  left for the next round stores its own word (`sfe_rounds.glsl`, `rounds_clear.cs`, `rounds_left.fs`,
  `MaterialRounds`), and FXC compiles every round; the ground is drawn in rounds on every backend
  (`MaterialRounds.EachRoundButTheLastLeavesTheNextAWordAPixel`).
- OpenGL was the one backend whose objects were the device's thread's alone (`anyThread()` false,
  `runOnWorkerThread` for textures through a shared context, five thread tests skipped there). Every backend now takes
  the one rule (`RenderHardwareInterface.h`, "Threads"): any thread makes, writes and lets go of objects; a write's bytes
  are copied once into upload memory; the device's thread does what was posted before the next list it begins. OpenGL
  posts what another thread asks to the device's thread (`DeviceMailbox`), the object stored at once with GL name 0;
  the bytes go into an `UploadArena` of persistently mapped coherent chunks (made on a hidden shared context off the
  device's thread), texels through `GL_PIXEL_UNPACK_BUFFER` on the device's thread too, buffers by
  `glCopyNamedBufferSubData`; a chunk is taken again past a fence after its copies. `anyThread` and `runOnWorkerThread`
  are gone; the five tests run on OpenGL; `UploadedMipLevelsAreTheOnesSampledBack` writes BC levels from another
  thread as well.
- OpenGL's `cmdCopyBuffer` copied as it was recorded, before the list was replayed, so after a dispatch in the same list
  it copied the buffer as it was before the frame (`CopyBufferAfterADispatchInTheSameListCopiesWhatItWrote`); it is a
  recorded command now, run in its place.
- An array of uniform blocks at one binding: Direct3D 11's shader model 5.0 has none (5.1, Direct3D 12's, has), and
  D3D11 bound the first block alone, silently. It refuses the draw aloud now, naming the set and binding; a block a
  binding, or a storage buffer.
- Handle ids never repeat past a slot's generation range on any backend (`HandleIdsNeverRepeatPastTheGenerationRange`,
  run on all four now; it was skipped off Vulkan after the others stopped repeating).
- OpenGL uniform blocks rebound by name after link (`DescriptorUniformBlockFollowsBindingNotName`): table removed,
  `layout(binding)` decides as on Vulkan; the sun-shadow mask had read its cascades from other buffers.
- OpenGL integer textures made with `GL_RGBA` pixels (`UnsignedIntegerTargetTakesADrawAndIsFetched`): no storage, an
  incomplete framebuffer; `GL_*_INTEGER` now.
- D3D11 one buffer in several storage bindings (`ComputeShaderWritesItsOutputWhenOneBufferFillsSeveralBindings`): the
  runtime dropped the whole bind; stand-ins for every binding after a buffer's first writable one.
- Depth format precision (`DepthFormatsResolveTheSameSubStepDepthDifferenceOnBothBackends`):
  `DEPTH_COMPONENT24/32` are `GL_DEPTH_COMPONENT32F` on OpenGL, matching Vulkan's `D32_SFLOAT`.
- OpenGL VAO configured while unbound (`ADepthArrayLayerKeepsTheDepthOfADrawWithAnIntegerVertexAttribute`):
  on Intel GL 4.6 `glVertexArrayAttribIFormat` applies to the bound VAO, so integer bone ids stayed a
  float and skinned vertices collapsed. The VAO is bound during setup.
- Engine, but the cause of the shadow cascade divergence: `Batcher` cached per batcher which buffer it had
  written to binding 3 of a set that four cascade batchers share. With one frame slot (OpenGL) the cache
  hit and cascades drew with another batcher's entity ids; with two (Vulkan) it always missed. Removed.
  Shadow cascades now match; Lighting 10% / mean 8.8 -> 1.3% / mean 0.005.
- Shader math (`ShaderMathMatchesAcrossBackendsExactlyWhereItIsIntegerBased`): float arithmetic is not
  bit-identical between the OpenGL driver's GLSL compiler and the SPIR-V path (contraction and common
  subexpressions differ; one `precise` moved which quantities matched). `fract(sin(x) * 43758.5453)`
  differed on a quarter of the pixels. The G-buffer coverage dither used it; it now uses `sfeHash12`
  from `sfe.glsl`, integer-only and bit-exact. `sky.fs` still has the sin hash but is not loaded.
- Vulkan took a pipeline's clip depth range from its compare op (`DepthCompareOpKeepsAndRejectsTheSameFragmentsOnBothBackends`,
  `DepthWriteOffLeavesTheStoredDepthAloneOnBothBackends`, failing since the reversed scene depth, 7bab0ff): Greater,
  GreaterEqual and Equal kept clip z 0..1 as it is, every other op halved OpenGL's -1..1, so in one pass a Greater
  draw was tested against the depth an Always draw had laid in the other range. The pass says it now
  (`RenderPassDepthAttachmentDesc::clipZeroToOne`, `AClipZeroToOnePassStoresClipDepthAsItIsWhateverThePipelinesCompareOp`),
  OpenGL by `glClipControl` at the pass's start.
- `readbackTexture`'s `layer` on a volume (`Texture3DSlicesReadBackByTheDepthIndexTheyWereUploadedAt`, failing since
  Vulkan made 3D images, a42460f): Vulkan copied from array layer `layer` of a 3D image, which has one
  (VUID-vkCmdCopyImageToBuffer-srcImage-07983), and OpenGL refused volumes. Both now read the slice at that depth and
  refuse one past the last; the test reads every slice so instead of sampling a `sampler3D`.
- Vulkan's validation layer, on for the suite since RhiTestMain sets `STELFORGE_VALIDATION`
  (`TextureFormatMatrixRoundTripsThroughCreateAndReadback`, VUID-vkCmdDraw-None-09600 at the submit): `readbackTexture`
  made its RGBA8 scratch after sending what was made (`sendInits`), so the scratch's first transition (UNDEFINED to
  shader-read) still waited in the queue while the blit into it, submitted at once, began from shader-read, the layout
  the scratch is counted in from the moment it is made. Every immediate submit (`executeImmediate`) now sends what was
  made before its own work. The layer's messages had been deduplicated for the whole process, so a later test's copy of
  an error went unheard; each instance now hears its own (`VulkanValidationSeen`).
- The full suite with Direct3D's debug layer hung for good (a process no kill could end) after "SEH exception with code
  0x87d thrown in TearDown()" of a Vulkan test. The D3D12 layer, once a D3D12 test turned it on, covers every D3D12
  device in the process, and NVIDIA's Vulkan presents through one of its own: at vkDestroyDevice of a device the test
  drew nothing on, the driver lets go of a resource still in flight on its queue (CORRUPTION), and the layer stopped
  there by an exception that gtest caught in the middle of the driver's call. The RHI's own D3D devices no longer stop
  (`SetBreakOnSeverity` off; they drain their messages and a test fails on them), and the test runner logs a stop from
  a device the RHI did not make and goes on. With the breaks off the driver's stop did not come at all: the whole suite
  passes (378, 8 skipped) with all three layers on.
- Readback had four rules, one per backend (`EveryKindOfFormatReadsBackByTheOneRule`, `RhiReadbackTests.cpp`): Vulkan
  blitted into an RGBA8 scratch (sRGB made linear, integer formats refused, an array layer past 0 read wrong, D16 and
  D24S8 bytes taken for floats), Direct3D kept an integer's low byte and a signed one's raw byte, OpenGL read through a
  framebuffer that takes no signed or shared-exponent format and no cube face. Every backend now copies raw texels and
  turns them into RGBA8 by `texelToRgba8`; the rows are turned over once, in the interface, for `ReadbackRows::Image`.
- `bytesPerPixel` left formats to a default of 4 bytes (R8UI, R16, RGBA16UI among them), so uploads read past or
  short of what was given and the memory tally was off; every format is named now, OpenGL's old ones given as RGBA8.
- A volume asked for mips: OpenGL made the levels and left them empty, Vulkan kept the asked count on the desc its
  barriers walked (`AVolumeAskedForMipsIsMadeWithOneAndSaysSo`); `madeMipLevels` is the one answer.
- `mapBuffer` off the device's thread went through on Vulkan alone (`MapBufferOffTheDeviceThreadIsRefused`).
- The latent list above, each by one rule in `RenderHardwareInterface.cpp` every backend calls (`RhiAgreementTests.cpp`):
  - ClampToBorder read opaque black on Vulkan and Direct3D, transparent black on OpenGL; `SamplerDesc::borderColor`
    now, opaque black by default (`SamplerMirrorAddressModesWrapAsTheSpecDescribes`).
  - A pass of width or height 0 covered the whole framebuffer from the origin on OpenGL, one pixel elsewhere; OpenGL
    cleared the whole attachment and Direct3D 11 a depth whole, whatever the area. `passViewport`/`passArea`: 0
    reaches the framebuffer's edge, the clears cover the area alone, Direct3D 11's depth by a draw
    (`APassClearsItsAreaAloneAndOneOfNoSizeReachesTheEdge`).
  - Texels at creation: OpenGL alone took an array's, and read its layers from `arrayLayers` where the others read
    `depth`; Vulkan blitted a chain for every format (integer and depth included, which Vulkan forbids), OpenGL made an
    integer texture's first level alone (incomplete), Direct3D left levels zero. `takesTexelsAtCreation` and
    `buildsMipChain` (`AnArraysTexelsAtCreationAreRefusedAloud`, `LevelsAFormatCannotBuildAreZero`).
  - `cmdBlit`: Vulkan took the first colour attachment at level 0, layer 0, blitted a multisampled image and a depth
    by Linear (both forbidden); OpenGL read the first attachment into every one; Direct3D 11 scaled from level 0 of
    any level. `blitKind`: each attachment into the one at its index at its level and layer, copied, resolved or
    scaled, a depth by Nearest (`CmdBlitCarriesEveryColourAttachmentAtItsLevelAndLayer`,
    `CmdBlitResolvesMultisampledColourAndScalesDepthByNearest`). Found by the first: Vulkan's framebuffer took a
    level's attachment by the texture's view of all levels, so it drew into level 0 (and the validation layer
    refused the framebuffer); an attachment of one level now gets a view of that level.

Ruled out by tests (identical on both backends): generated mips (power-of-two), edge rasterisation and
shared-edge ownership, bilinear sampling at sub-texel positions, depth array layer render + readback.

Open: an intermittent run-to-run difference of one whole character on both backends (engine timing,
see the determinism notes above) still lands in single cross-backend comparisons and has to be
separated by repeated runs.

## One rule for what a list binds, 12-06 (`RhiRulesTests.cpp`, `RhiRenderPassTests.cpp`)

Closed, each on all four backends; the bullets above that name them are history:

- OpenGL put every set of a point on its units again after a dispatch, each by the layout it was bound with: a set
  bound for the pipeline before, past the new one's sets, landed over its units (the sky cover rays' shadow map took
  another set's sampler, buffers took others'; the GPU hung, the driver reset it, at last a bugcheck). A draw reads the
  sets by its own pipeline's layout and only those it has, again at every change of pipeline
  (`ASetBoundForThePipelineBeforeTakesNothingOfTheNextOne`). A block the driver keeps that the SPIR-V drops (grass.vs's
  `SfeMaterials`, read only by a function it never calls) sat at unit 0: now at a unit past the layout's.

- Set indices on OpenGL ("Descriptor *set* indices exist on Vulkan and nowhere on OpenGL", "Binding 15 is reserved on
  OpenGL only"): OpenGL lays each pipeline's units out by its sets (`OpenGLRHI::bindUnits`) and moves every resource of
  the program to its unit by its SPIR-V name; the push block sits at the device's last uniform buffer unit
  (`SetsWithTheSameBindingNumberReachTheirOwnBuffers`, `ADescriptorAtBindingFifteenAndThePushConstantsAreApart`). The
  text rule on the engine's shaders (`UserFrameSet::ruleBreaks`) and its two tests went with it.
- "Both OpenGL bind paths need the pipeline first" and the `slot` as an index: vertex and index buffers by binding
  number, kept across pipelines, put on the pipeline's vertex array as a draw runs, as Direct3D 11 does
  (`AVertexBufferBoundBeforeThePipelineStaysAcrossPipelines`).
- "`OpenGLRHI::execDrawIndexedIndirect` ignores `m_currentIndexOffset`": the interface takes indices from the buffer's
  start for an indexed indirect draw; one with the buffer bound at an offset is refused aloud everywhere
  (`AnIndexedIndirectDrawWithTheIndexBufferAtAnOffsetIsRefusedAloud`).
- "Drawing with a genuinely dead pipeline handle diverges", "`VulkanRHI::cmdBindDescriptorSets` returns early": a
  pipeline that is not live is refused aloud and leaves none at either point; a set that is not live refuses the whole
  bind aloud; a draw or a dispatch with no live pipeline of its kind is dropped aloud
  (`ABoundPipelineThatIsNotLiveDropsTheDrawsAfterIt`, `ASetThatIsNotLiveRefusesTheWholeBind`,
  `ADrawOrADispatchWithNoPipelineOfItsKindIsDroppedAloud`). OpenGL keeps a pipeline and sets a bind point as the others
  do (`ADispatchBetweenPassesLeavesTheGraphicsPipelineAndSets`); sets bound with no layout take the pipeline bound
  last's, at its point (Direct3D took graphics always).
- "`CompareOp::None` means opposite things", "`DepthStencilStateDesc{ depthTest = false, depthWrite = true }`":
  `depthRule` -- no depth written with its test off, as every API takes it (a depth written for every fragment is a
  test by Always), `None` there is Always (`DepthWriteOffLeavesTheStoredDepthAloneOnBothBackends`, all four backends).
  The GUI pass asks `{ false, false }` now, not `{ false }`.
- "`SamplerDesc` has no mip-filter field": `FilterMode` names the four mip modes; each backend reads the filter by parts
  (`EveryMipFilterReadsTheLevelAskedAndNoneReadsLevelZero`).
- "`AttachmentStoreOp` never reaches the OpenGL backend": `DontCare` is let go of on OpenGL and Direct3D at a pass's
  start and end, its contents after undefined (Direct3D 11 hands back other bytes; `AttachmentsNotCaredAboutPassValidation`,
  `AttachmentStoreOpStoreKeepsWhatThePassDrewAndDontCareRuns`).
- A map for writing leaves what was not written undefined (OpenGL copies an upload slice over the whole buffer).
- "`overrideClearColors` has no length": a span, the attachments past it take the pass's own clear
  (`PerBeginClearOverridesBeatTheValuesBakedIntoTheRenderPass`).
- "`getBackbufferFramebuffer` returns opposite things", "Drawing into the backbuffer faults on Vulkan", "a blit into the
  backbuffer is a latch": the call is gone, the window is no framebuffer; a blit into none names what present() shows, a
  pass with none, a framebuffer let go of and a blit inside a pass are refused aloud
  (`TheWindowIsReachedByABlitIntoNoFramebufferAndNoPassDrawsIntoIt`,
  `FramebuffersThatAreNotLiveAndBlitsInsideAPassAreRefusedAloud`). Direct3D ended a pass a blit was recorded in.
- OpenGL's map for writing and its transient buffer write once into upload memory, copied on the GPU
  (`ABufferMappedForWritingHoldsWhatWasWritten`).
