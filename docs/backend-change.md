# The backend changed while it runs

Every graphics part of the engine can end its life on the device and begin it again without the world ending: the
device is made anew, on the same backend or another, between two frames. For debugging one backend against another in
the same run: `Engine::askBackend`, the bridge command `backend {"name": "d3d12"}` or the debug UI's Engine > Backend
(the same backend makes the device anew).

What holds anything on the device joins its life (`renderModule/DeviceLife.h`) with two calls: `end` lets go of every
device object it holds and keeps what the CPU has, `begin` makes them again on the device there is now from what it kept.
The assets join first and begin first (`Layer::Assets`: the textures, read again from their files or made again by whoever
made them in memory, `TextureHandler::madeBy`; the meshes, written again where they lay, a streamed one with the levels it
held; the fonts, the sky's tables), then the systems (`Layer::Systems`: the renderer with its passes, frame sets and the
scene's lists, then a game's systems). Ids are not kept: a new device gives new handles, so nothing keeps one across a
change -- a material names its texture (`MaterialData::texture`, read on the device by `device()`), a pass takes what it
binds as it is made, a cache keyed by a handle is let go of with the device. A part that holds through a `Membership`
leaves as it goes.

At the start of the next frame (`Engine::changeBackend`) the device's thread is stopped, every part ends, last joined
first, and the front every cached `RenderHardwareInterface*` points at (`rhi/RhiSwitch.h`) makes the new device. The
front books every object made and let go of through it, by kind and name: it refuses to change while anything is left
on the old device, and names what is (`RhiSwitch::live`). Between the old device and the new, the window is made again
for the next backend (`Window::remake`: a GL context for OpenGL, none for the rest); a backend that cannot make a
device puts it back on the one it was on. Then every part begins and the device's thread starts again. Calls from
other threads wait at the front's gate meanwhile. `engine_tests`' `DeviceLife` test makes the device anew twice on the
None backend and checks the passes, the world and what the device holds are as they were.
